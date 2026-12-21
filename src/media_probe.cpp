#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "media_probe.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixdesc.h>
}

#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace
{
    int InterruptCallback(void* opaque)
    {
        const auto* cancelled = static_cast<const std::atomic_bool*>(opaque);
        return cancelled && cancelled->load() ? 1 : 0;
    }

    std::wstring WidenAscii(const char* value)
    {
        if (!value)
            return L"";
        std::wstring result;
        while (*value)
            result.push_back(static_cast<unsigned char>(*value++));
        return result;
    }

    std::wstring AvErrorText(int code)
    {
        char buffer[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(code, buffer, sizeof(buffer));
        return WidenAscii(buffer);
    }

    bool ToUtf8(const std::wstring& value, std::string& result)
    {
        const int required = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, value.c_str(), -1,
            nullptr, 0, nullptr, nullptr);
        if (required <= 1)
            return false;

        std::vector<char> buffer(static_cast<size_t>(required));
        if (WideCharToMultiByte(
                CP_UTF8, WC_ERR_INVALID_CHARS, value.c_str(), -1,
                buffer.data(), required, nullptr, nullptr) != required)
            return false;

        result.assign(buffer.data());
        return true;
    }

    bool IsSupportedVideo(AVCodecID id)
    {
        return id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC;
    }

    bool IsSupportedAudio(AVCodecID id)
    {
        return id == AV_CODEC_ID_AAC ||
            id == AV_CODEC_ID_AC3 ||
            id == AV_CODEC_ID_EAC3;
    }

    std::wstring FormatDuration(int64_t duration)
    {
        if (duration == AV_NOPTS_VALUE || duration < 0)
            return L"時間不明";

        const int64_t totalSeconds = duration / AV_TIME_BASE;
        const int64_t hours = totalSeconds / 3600;
        const int64_t minutes = (totalSeconds / 60) % 60;
        const int64_t seconds = totalSeconds % 60;

        wchar_t buffer[64]{};
        swprintf_s(buffer, _countof(buffer), L"%02lld:%02lld:%02lld",
            static_cast<long long>(hours),
            static_cast<long long>(minutes),
            static_cast<long long>(seconds));
        return buffer;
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

    struct CodecOwner
    {
        AVCodecContext* context = nullptr;
        ~CodecOwner() { avcodec_free_context(&context); }
    };

    struct PacketOwner
    {
        AVPacket* packet = av_packet_alloc();
        ~PacketOwner() { av_packet_free(&packet); }
    };

    struct FrameOwner
    {
        AVFrame* frame = av_frame_alloc();
        ~FrameOwner() { av_frame_free(&frame); }
    };

    bool DecodeFirstVideoFrame(
        AVFormatContext* format,
        AVStream* stream,
        const std::atomic_bool& cancelled,
        std::wstring& pixelFormat,
        std::wstring& error,
        VideoFrame& outputFrame)
    {
        const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!decoder)
        {
            error = L"映像デコーダーが見つかりません。";
            return false;
        }

        CodecOwner codec;
        codec.context = avcodec_alloc_context3(decoder);
        PacketOwner packet;
        FrameOwner frame;
        if (!codec.context || !packet.packet || !frame.frame)
        {
            error = L"映像デコード用メモリを確保できません。";
            return false;
        }

        int result = avcodec_parameters_to_context(codec.context, stream->codecpar);
        if (result < 0)
        {
            error = L"映像デコーダーの初期化に失敗しました: " + AvErrorText(result);
            return false;
        }
        codec.context->pkt_timebase = stream->time_base;

        result = avcodec_open2(codec.context, decoder, nullptr);
        if (result < 0)
        {
            error = L"映像デコーダーを開始できません: " + AvErrorText(result);
            return false;
        }

        constexpr int kMaximumPackets = 1000;
        for (int count = 0; count < kMaximumPackets; ++count)
        {
            if (cancelled.load())
            {
                error = L"映像デコードはキャンセルされました。";
                return false;
            }

            result = av_read_frame(format, packet.packet);
            if (result < 0)
            {
                if (result == AVERROR_EOF)
                    break;
                error = L"映像デコード用パケットを読み込めません: " + AvErrorText(result);
                return false;
            }

            if (packet.packet->stream_index == stream->index)
            {
                result = avcodec_send_packet(codec.context, packet.packet);
                av_packet_unref(packet.packet);
                if (result < 0 && result != AVERROR(EAGAIN))
                {
                    error = L"映像パケットをデコーダーへ送れません: " + AvErrorText(result);
                    return false;
                }

                result = avcodec_receive_frame(codec.context, frame.frame);
                if (result == 0)
                {
                    const char* name = av_get_pix_fmt_name(
                        static_cast<AVPixelFormat>(frame.frame->format));
                    pixelFormat = WidenAscii(name ? name : "unknown");
                    const AVPixelFormat format = static_cast<AVPixelFormat>(frame.frame->format);
                    if (format != AV_PIX_FMT_YUV420P && format != AV_PIX_FMT_YUVJ420P) {
                        error = L"現在の映像表示が対応していない色形式です: " + pixelFormat;
                        return false;
                    }
                    const int width = frame.frame->width;
                    const int height = frame.frame->height;
                    const int chromaWidth = (width + 1) / 2;
                    const int chromaHeight = (height + 1) / 2;
                    if (frame.frame->linesize[0] < width ||
                        frame.frame->linesize[1] < chromaWidth ||
                        frame.frame->linesize[2] < chromaWidth) {
                        error = L"映像フレームの行データが不正です。";
                        return false;
                    }
                    outputFrame.width = width;
                    outputFrame.height = height;
                    outputFrame.fullRange = format == AV_PIX_FMT_YUVJ420P ||
                        frame.frame->color_range == AVCOL_RANGE_JPEG;
                    outputFrame.bt709 = frame.frame->colorspace == AVCOL_SPC_BT709 ||
                        (frame.frame->colorspace == AVCOL_SPC_UNSPECIFIED && height >= 720);
                    outputFrame.y.resize(static_cast<size_t>(width) * height);
                    outputFrame.u.resize(static_cast<size_t>(chromaWidth) * chromaHeight);
                    outputFrame.v.resize(static_cast<size_t>(chromaWidth) * chromaHeight);
                    for (int row = 0; row < height; ++row)
                        std::memcpy(outputFrame.y.data() + static_cast<size_t>(row) * width,
                            frame.frame->data[0] + static_cast<ptrdiff_t>(row) * frame.frame->linesize[0], width);
                    for (int row = 0; row < chromaHeight; ++row) {
                        std::memcpy(outputFrame.u.data() + static_cast<size_t>(row) * chromaWidth,
                            frame.frame->data[1] + static_cast<ptrdiff_t>(row) * frame.frame->linesize[1], chromaWidth);
                        std::memcpy(outputFrame.v.data() + static_cast<size_t>(row) * chromaWidth,
                            frame.frame->data[2] + static_cast<ptrdiff_t>(row) * frame.frame->linesize[2], chromaWidth);
                    }
                    return true;
                }
                if (result != AVERROR(EAGAIN) && result != AVERROR_EOF)
                {
                    error = L"映像フレームをデコードできません: " + AvErrorText(result);
                    return false;
                }
            }
            else
            {
                av_packet_unref(packet.packet);
            }
        }

        error = L"先頭の映像フレームを取得できませんでした。";
        return false;
    }
}

bool ProbeMp4File(
    const std::wstring& path,
    const std::atomic_bool& cancelled,
    std::wstring& summary,
    std::wstring& error,
    VideoFrame& firstFrame,
    double& durationSeconds)
{
    std::string utf8Path;
    if (!ToUtf8(path, utf8Path))
    {
        error = L"ファイルパスをUTF-8に変換できません。";
        return false;
    }

    FormatOwner owner;
    owner.context = avformat_alloc_context();
    if (!owner.context)
    {
        error = L"FFmpegのメモリ確保に失敗しました。";
        return false;
    }

    owner.context->interrupt_callback.callback = InterruptCallback;
    owner.context->interrupt_callback.opaque =
        const_cast<std::atomic_bool*>(&cancelled);

    int result = avformat_open_input(
        &owner.context, utf8Path.c_str(), nullptr, nullptr);
    if (result < 0)
    {
        error = cancelled.load()
            ? L"読み込みはキャンセルされました。"
            : L"MP4を開けません: " + AvErrorText(result);
        return false;
    }

    if (!owner.context->iformat ||
        !owner.context->iformat->name ||
        std::string(owner.context->iformat->name).find("mp4") == std::string::npos)
    {
        error = L"拡張子はMP4ですが、MP4コンテナとして認識できません。";
        return false;
    }

    result = avformat_find_stream_info(owner.context, nullptr);
    if (result < 0)
    {
        error = cancelled.load()
            ? L"読み込みはキャンセルされました。"
            : L"MP4のストリーム情報を取得できません: " + AvErrorText(result);
        return false;
    }

    if (cancelled.load())
    {
        error = L"読み込みはキャンセルされました。";
        return false;
    }

    durationSeconds = owner.context->duration > 0
        ? static_cast<double>(owner.context->duration) / AV_TIME_BASE : 0.0;

    AVStream* videoStream = nullptr;
    AVStream* audioStream = nullptr;
    unsigned int videoCount = 0;
    unsigned int audioCount = 0;

    for (unsigned int i = 0; i < owner.context->nb_streams; ++i)
    {
        AVStream* stream = owner.context->streams[i];
        if (!stream || !stream->codecpar)
            continue;

        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
        {
            ++videoCount;
            videoStream = stream;
        }
        else if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
        {
            ++audioCount;
            audioStream = stream;
        }
    }

    if (videoCount != 1 || !videoStream)
    {
        error = L"映像トラックが1本ではないため、このファイルは扱えません。";
        return false;
    }

    const AVCodecParameters* video = videoStream->codecpar;
    if (!IsSupportedVideo(video->codec_id))
    {
        error = L"対応していない映像コーデックです: " +
            WidenAscii(avcodec_get_name(video->codec_id));
        return false;
    }

    if (!avcodec_find_decoder(video->codec_id))
    {
        error = L"映像デコーダーが利用できません。";
        return false;
    }

    if (video->width <= 0 || video->height <= 0 ||
        video->width > 3840 || video->height > 2160)
    {
        error = L"映像サイズが対応範囲外です（最大3840×2160）。";
        return false;
    }

    if (audioCount > 1)
    {
        error = L"音声トラックが複数あるファイルは初期版では扱えません。";
        return false;
    }

    if (audioStream)
    {
        const AVCodecParameters* audio = audioStream->codecpar;
        if (!IsSupportedAudio(audio->codec_id))
        {
            error = L"対応していない音声コーデックです: " +
                WidenAscii(avcodec_get_name(audio->codec_id));
            return false;
        }

        if (!avcodec_find_decoder(audio->codec_id))
        {
            error = L"音声デコーダーが利用できません。";
            return false;
        }
    }

    int64_t duration = owner.context->duration;
    if (duration == AV_NOPTS_VALUE && videoStream->duration != AV_NOPTS_VALUE)
    {
        duration = av_rescale_q(
            videoStream->duration, videoStream->time_base, AV_TIME_BASE_Q);
    }

    summary = L"読み込み成功: " +
        WidenAscii(avcodec_get_name(video->codec_id)) + L" " +
        std::to_wstring(video->width) + L"x" +
        std::to_wstring(video->height) + L" / ";

    if (audioStream)
        summary += WidenAscii(avcodec_get_name(audioStream->codecpar->codec_id));
    else
        summary += L"音声なし";

    std::wstring pixelFormat;
    if (!DecodeFirstVideoFrame(
            owner.context, videoStream, cancelled, pixelFormat, error, firstFrame))
        return false;

    summary += L" / " + FormatDuration(duration);
    summary += L"\\r\\n映像デコード確認済み（" + pixelFormat + L"）";
    return true;
}
