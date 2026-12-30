#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "media_probe.h"
#include "d3d11_decoder.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixdesc.h>
#include <libavutil/hwcontext.h>
}

#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>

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

        std::string converted(static_cast<size_t>(required), '\0');
        if (WideCharToMultiByte(
                CP_UTF8, WC_ERR_INVALID_CHARS, value.c_str(), -1,
                converted.data(), required, nullptr, nullptr) != required)
            return false;

        converted.pop_back();
        result.swap(converted);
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
        VideoRenderer* renderer,
        VideoFrame& outputFrame)
    {
        const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!decoder)
        {
            error = L"映像デコーダーが見つかりません。";
            return false;
        }

        SharedD3D11DecoderState hardwareState;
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
        // This decoder is used only to obtain the first display frame.
        // Avoid FFmpeg's automatic worker-thread allocation for this short task.
        codec.context->thread_count = 1;
        const bool hardwareConfigured = ConfigureSharedD3D11Decoder(
            codec.context, decoder, renderer, &hardwareState);
        result = avcodec_open2(codec.context, decoder, nullptr);
        if (result < 0 && hardwareConfigured)
        {
            // Hardware is optional: recreate a clean software decoder on failure.
            avcodec_free_context(&codec.context);
            codec.context = avcodec_alloc_context3(decoder);
            if (!codec.context)
            {
                error = L"映像デコード用メモリを確保できません。";
                return false;
            }
            result = avcodec_parameters_to_context(codec.context, stream->codecpar);
            if (result < 0)
            {
                error = L"映像デコーダーの初期化に失敗しました: " + AvErrorText(result);
                return false;
            }
            codec.context->pkt_timebase = stream->time_base;
            codec.context->thread_count = 1;
            hardwareState.enabled = false;
            hardwareState.pixelFormat = AV_PIX_FMT_NONE;
            result = avcodec_open2(codec.context, decoder, nullptr);
        }
        if (result < 0)
        {
            error = L"映像デコーダーを開始できません: " + AvErrorText(result);
            return false;
        }

        const auto copyFirstFrame = [&]() -> bool
        {
            const char* name = av_get_pix_fmt_name(
                static_cast<AVPixelFormat>(frame.frame->format));
            pixelFormat = WidenAscii(name ? name : "unknown");
            const AVPixelFormat format = static_cast<AVPixelFormat>(frame.frame->format);
            const int width = frame.frame->width;
            const int height = frame.frame->height;
            if (!IsSupportedFrameSize(width, height))
            {
                error = L"映像フレームの寸法が不正です。";
                return false;
            }
            const int chromaWidth = (width + 1) / 2;
            const int chromaHeight = (height + 1) / 2;
            const std::int64_t framePts = frame.frame->best_effort_timestamp;
            outputFrame.width = width;
            outputFrame.height = height;
            outputFrame.timestampValid = framePts != AV_NOPTS_VALUE &&
                stream->time_base.num > 0 && stream->time_base.den > 0;
            if (outputFrame.timestampValid) {
                const std::int64_t origin = stream->start_time != AV_NOPTS_VALUE
                    ? stream->start_time : 0;
                outputFrame.pts = framePts;
                outputFrame.timeBaseNum = stream->time_base.num;
                outputFrame.timeBaseDen = stream->time_base.den;
                outputFrame.seconds = static_cast<double>(framePts - origin) *
                    av_q2d(stream->time_base);
            }
            outputFrame.fullRange = format == AV_PIX_FMT_YUVJ420P ||
                frame.frame->color_range == AVCOL_RANGE_JPEG;
            outputFrame.bt709 = frame.frame->colorspace == AVCOL_SPC_BT709 ||
                (frame.frame->colorspace == AVCOL_SPC_UNSPECIFIED && height >= 720);

            const auto retainDecodedFrame = [&]() -> bool {
                AVFrame* retained = av_frame_alloc();
                if (!retained || av_frame_ref(retained, frame.frame) < 0) {
                    av_frame_free(&retained);
                    error = L"先頭フレームを保持できません。";
                    return false;
                }
                outputFrame.decodedFrame = std::shared_ptr<AVFrame>(
                    retained, [](AVFrame* value) { av_frame_free(&value); });
                return true;
            };

            if (format == AV_PIX_FMT_D3D11) {
                const auto* frames = frame.frame->hw_frames_ctx
                    ? reinterpret_cast<const AVHWFramesContext*>(
                        frame.frame->hw_frames_ctx->data) : nullptr;
                if (!hardwareState.enabled || !frame.frame->data[0] || !frames ||
                    frames->sw_format != AV_PIX_FMT_NV12 ||
                    !IsSupportedFrameSize(width, height) ||
                    (width & 1) || (height & 1)) {
                    error = L"D3D11映像フレームの形式が対応していません。";
                    return false;
                }
                return retainDecodedFrame();
            }

            if (format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUVJ420P) {
                if (!frame.frame->data[0] || !frame.frame->data[1] ||
                    !frame.frame->data[2] ||
                    frame.frame->linesize[0] < width ||
                    frame.frame->linesize[1] < chromaWidth ||
                    frame.frame->linesize[2] < chromaWidth) {
                    error = L"映像フレームの行データが不正です。";
                    return false;
                }
                return retainDecodedFrame();
            }

            // Software NV12 is converted to the renderer's planar CPU format.
            if (format != AV_PIX_FMT_NV12 || !frame.frame->data[0] ||
                !frame.frame->data[1] || frame.frame->linesize[0] < width ||
                frame.frame->linesize[1] < chromaWidth * 2) {
                error = L"現在の映像表示が対応していない色形式です: " + pixelFormat;
                return false;
            }
            outputFrame.y.resize(static_cast<size_t>(width) * height);
            outputFrame.u.resize(static_cast<size_t>(chromaWidth) * chromaHeight);
            outputFrame.v.resize(static_cast<size_t>(chromaWidth) * chromaHeight);
            for (int row = 0; row < height; ++row)
                std::memcpy(outputFrame.y.data() + static_cast<size_t>(row) * width,
                    frame.frame->data[0] + static_cast<ptrdiff_t>(row) *
                        frame.frame->linesize[0], width);
            for (int row = 0; row < chromaHeight; ++row) {
                const auto* sourceUv = frame.frame->data[1] +
                    static_cast<ptrdiff_t>(row) * frame.frame->linesize[1];
                auto* destinationU = outputFrame.u.data() +
                    static_cast<size_t>(row) * chromaWidth;
                auto* destinationV = outputFrame.v.data() +
                    static_cast<size_t>(row) * chromaWidth;
                for (int column = 0; column < chromaWidth; ++column) {
                    destinationU[column] = sourceUv[column * 2];
                    destinationV[column] = sourceUv[column * 2 + 1];
                }
            }
            return true;
        };

        const auto receiveAvailable = [&]() -> int
        {
            while (!cancelled.load())
            {
                const int receive = avcodec_receive_frame(codec.context, frame.frame);
                if (receive == 0)
                    return copyFirstFrame() ? 1 : -1;
                if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF)
                    return 0;
                error = L"映像フレームをデコードできません: " + AvErrorText(receive);
                return -1;
            }
            error = L"映像デコードはキャンセルされました。";
            return -1;
        };

        constexpr int kMaximumPackets = 1000;
        bool reachedEof = false;
        for (int count = 0; count < kMaximumPackets; ++count)
        {
            if (cancelled.load())
            {
                error = L"映像デコードはキャンセルされました。";
                return false;
            }
            result = av_read_frame(format, packet.packet);
            if (result == AVERROR_EOF)
            {
                reachedEof = true;
                break;
            }
            if (result < 0)
            {
                error = L"映像デコード用パケットを読み込めません: " + AvErrorText(result);
                return false;
            }
            if (packet.packet->stream_index != stream->index)
            {
                av_packet_unref(packet.packet);
                continue;
            }

            int send = avcodec_send_packet(codec.context, packet.packet);
            while (send == AVERROR(EAGAIN) && !cancelled.load())
            {
                const int received = receiveAvailable();
                if (received != 0)
                    return received > 0;
                send = avcodec_send_packet(codec.context, packet.packet);
            }
            if (cancelled.load())
            {
                error = L"映像デコードはキャンセルされました。";
                return false;
            }
            if (send < 0)
            {
                error = L"映像パケットをデコーダーへ送れません: " + AvErrorText(send);
                return false;
            }
            av_packet_unref(packet.packet);
            const int received = receiveAvailable();
            if (received != 0)
                return received > 0;
        }

        if (!reachedEof)
        {
            error = L"先頭の映像フレームを取得できませんでした。";
            return false;
        }

        int flush = avcodec_send_packet(codec.context, nullptr);
        while (flush == AVERROR(EAGAIN) && !cancelled.load())
        {
            const int received = receiveAvailable();
            if (received != 0)
                return received > 0;
            flush = avcodec_send_packet(codec.context, nullptr);
        }
        if (cancelled.load())
        {
            error = L"映像デコードはキャンセルされました。";
            return false;
        }
        if (flush < 0 && flush != AVERROR_EOF)
        {
            error = L"映像デコーダーを終了できません: " + AvErrorText(flush);
            return false;
        }
        const int received = receiveAvailable();
        if (received != 0)
            return received > 0;

        error = L"先頭の映像フレームを取得できませんでした。";
        return false;
    }
}

bool ProbeMp4File(
    const std::wstring& path,
    const std::atomic_bool& cancelled,
    std::wstring& error,
    VideoRenderer* renderer,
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

    if (!IsSupportedFrameSize(video->width, video->height))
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

    for (unsigned int i = 0; i < owner.context->nb_streams; ++i) {
        if (owner.context->streams[i] && owner.context->streams[i] != videoStream)
            owner.context->streams[i]->discard = AVDISCARD_ALL;
    }

    std::wstring pixelFormat;
    if (!DecodeFirstVideoFrame(
            owner.context, videoStream, cancelled, pixelFormat, error, renderer, firstFrame))
        return false;

    return true;
}
