#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "lossless_export.h"
#include "access_unit_inspector.h"
#include "mp4_duration_patcher.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
}
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <string>
#include <vector>

namespace {
struct PriorityRestore {
    HANDLE process = GetCurrentProcess();
    DWORD previous = GetPriorityClass(process);
    PriorityRestore() { SetPriorityClass(process, HIGH_PRIORITY_CLASS); }
    ~PriorityRestore() { if (previous) SetPriorityClass(process, previous); }
};
struct FileLock {
    HANDLE handle = INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION initial{};
    ~FileLock() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    bool Open(const std::wstring& path, const LosslessSourceIdentity& expected) {
        handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &initial)) return false;
        const std::uint64_t size = (static_cast<std::uint64_t>(initial.nFileSizeHigh) << 32) | initial.nFileSizeLow;
        const std::uint64_t write = (static_cast<std::uint64_t>(initial.ftLastWriteTime.dwHighDateTime) << 32) | initial.ftLastWriteTime.dwLowDateTime;
        const std::uint64_t index = (static_cast<std::uint64_t>(initial.nFileIndexHigh) << 32) | initial.nFileIndexLow;
        return expected.valid && expected.size == size && expected.lastWrite == write &&
            expected.volumeSerial == initial.dwVolumeSerialNumber && expected.fileIndex == index;
    }
    bool Unchanged() const {
        BY_HANDLE_FILE_INFORMATION now{};
        return handle != INVALID_HANDLE_VALUE && GetFileInformationByHandle(handle, &now) &&
            now.nFileSizeHigh == initial.nFileSizeHigh &&
            now.nFileSizeLow == initial.nFileSizeLow &&
            CompareFileTime(&now.ftLastWriteTime, &initial.ftLastWriteTime) == 0 &&
            now.dwVolumeSerialNumber == initial.dwVolumeSerialNumber &&
            now.nFileIndexHigh == initial.nFileIndexHigh &&
            now.nFileIndexLow == initial.nFileIndexLow;
    }
};
struct FormatOwner {
    AVFormatContext* context = nullptr;
    ~FormatOwner() {
        if (!context) return;
        if (context->iformat) {
            avformat_close_input(&context);
            return;
        }
        if (context->pb && context->oformat && !(context->oformat->flags & AVFMT_NOFILE))
            avio_closep(&context->pb);
        avformat_free_context(context);
    }
};
struct TempCleanup {
    std::wstring path;
    ~TempCleanup() { if (!path.empty()) DeleteFileW(path.c_str()); }
};
struct PacketOwner {
    AVPacket* packet = av_packet_alloc();
    ~PacketOwner() { av_packet_free(&packet); }
};
struct InterruptState { const std::atomic_bool* cancelled = nullptr; };
int Interrupt(void* opaque) {
    const auto* state = static_cast<const InterruptState*>(opaque);
    return state && state->cancelled && state->cancelled->load() ? 1 : 0;
}
bool ToUtf8(const std::wstring& value, std::string& output) {
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.c_str(),
        -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return false;
    std::string converted(static_cast<std::size_t>(n), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.c_str(), -1,
        converted.data(), n, nullptr, nullptr) != n) return false;
    converted.pop_back();
    output.swap(converted);
    return true;
}
std::wstring AvError(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(code, text, sizeof(text));
    const int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (n <= 1) return L"FFmpeg error " + std::to_wstring(code);
    std::wstring result(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), n);
    result.resize(static_cast<std::size_t>(n - 1));
    return result;
}
bool SupportedVideo(AVCodecID id) {
    return id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC;
}
bool SupportedAudio(AVCodecID id) {
    return id == AV_CODEC_ID_AAC || id == AV_CODEC_ID_AC3 || id == AV_CODEC_ID_EAC3;
}
bool SamePath(const std::wstring& a, const std::wstring& b) {
    std::vector<wchar_t> x(32768), y(32768);
    const DWORD nx = GetFullPathNameW(a.c_str(), static_cast<DWORD>(x.size()), x.data(), nullptr);
    const DWORD ny = GetFullPathNameW(b.c_str(), static_cast<DWORD>(y.size()), y.data(), nullptr);
    return nx && ny && nx < x.size() && ny < y.size() &&
        CompareStringOrdinal(x.data(), -1, y.data(), -1, TRUE) == CSTR_EQUAL;
}
bool CreateTemp(const std::wstring& output, std::wstring& temp) {
    for (unsigned int i = 0; i < 32; ++i) {
        temp = output + L".tmp-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetTickCount64() + i);
        HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return true; }
        if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS)
            return false;
    }
    return false;
}
bool WritePacket(AVFormatContext* output, AVPacket* packet, AVStream* in,
    AVStream* out, std::int64_t startShift, std::int64_t& previousDts, std::wstring& error) {
    av_packet_rescale_ts(packet, in->time_base, out->time_base);
    if (packet->pts != AV_NOPTS_VALUE) packet->pts -= startShift;
    if (packet->dts != AV_NOPTS_VALUE) packet->dts -= startShift;
    packet->stream_index = out->index;
    packet->pos = -1;
    if (packet->dts != AV_NOPTS_VALUE) {
        if (previousDts != AV_NOPTS_VALUE && packet->dts < previousDts) {
            error = L"出力パケットのDTSが単調増加していません。安全のため保存を中止しました。";
            return false;
        }
        previousDts = packet->dts;
    }
    const int r = av_interleaved_write_frame(output, packet);
    if (r < 0) { error = L"MP4へのパケット書き込みに失敗しました: " + AvError(r); return false; }
    return true;
}
bool DecodeVideoBoundary(AVFormatContext* format, AVStream* stream,
    std::int64_t presentationStart, std::int64_t presentationEnd,
    bool verifyStart, std::int64_t expectedLastFramePts,
    const std::atomic_bool& cancelled, std::wstring& error) {
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) {
        error = L"保存後検証で映像デコーダーを取得できません。";
        return false;
    }
    AVCodecContext* decoder = avcodec_alloc_context3(codec);
    if (!decoder) {
        error = L"保存後検証用の映像デコーダーを確保できません。";
        return false;
    }
    struct DecoderCleanup {
        AVCodecContext* value;
        ~DecoderCleanup() { avcodec_free_context(&value); }
    } decoderCleanup{ decoder };

    int code = avcodec_parameters_to_context(decoder, stream->codecpar);
    if (code < 0) {
        error = L"保存後検証用の映像情報を設定できません: " + AvError(code);
        return false;
    }
    decoder->pkt_timebase = stream->time_base;
    decoder->thread_count = 1;
    code = avcodec_open2(decoder, codec, nullptr);
    if (code < 0) {
        error = L"保存後検証用の映像デコーダーを初期化できません: " + AvError(code);
        return false;
    }

    const std::int64_t seekTarget = verifyStart
        ? presentationStart : (presentationEnd > 0 ? presentationEnd - 1 : presentationEnd);
    code = av_seek_frame(format, stream->index, seekTarget, AVSEEK_FLAG_BACKWARD);
    if (code < 0) {
        error = L"保存後検証で映像境界へ移動できません: " + AvError(code);
        return false;
    }
    avcodec_flush_buffers(decoder);

    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (!packet || !frame) {
        av_packet_free(&packet);
        av_frame_free(&frame);
        error = L"保存後検証用の映像バッファを確保できません。";
        return false;
    }

    bool sawVisibleFrame = false;
    std::int64_t firstVisibleFramePts = AV_NOPTS_VALUE;
    std::int64_t lastVisibleFramePts = AV_NOPTS_VALUE;
    bool checkedStartPacket = false;
    std::int64_t previousDts = AV_NOPTS_VALUE;
    std::uint32_t videoPacketCount = 0;
    const std::uint32_t packetLimit = verifyStart ? 64u : 4096u;

    const auto receiveFrames = [&]() -> bool {
        for (;;) {
            const int receiveResult = avcodec_receive_frame(decoder, frame);
            if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF)
                return true;
            if (receiveResult < 0) {
                error = L"保存後検証で映像フレームをデコードできません: " + AvError(receiveResult);
                return false;
            }
            std::int64_t timestamp = frame->best_effort_timestamp;
            if (timestamp == AV_NOPTS_VALUE) timestamp = frame->pts;
            if (timestamp != AV_NOPTS_VALUE &&
                timestamp >= presentationStart && timestamp < presentationEnd) {
                sawVisibleFrame = true;
                if (firstVisibleFramePts == AV_NOPTS_VALUE || timestamp < firstVisibleFramePts)
                    firstVisibleFramePts = timestamp;
                if (lastVisibleFramePts == AV_NOPTS_VALUE || timestamp > lastVisibleFramePts)
                    lastVisibleFramePts = timestamp;
            }
            av_frame_unref(frame);
        }
    };

    bool reachedEof = false;
    while (!cancelled.load()) {
        code = av_read_frame(format, packet);
        if (code == AVERROR_EOF) {
            reachedEof = true;
            break;
        }
        if (code < 0) {
            error = L"保存後検証で映像パケットを読み込めません: " + AvError(code);
            break;
        }
        if (packet->stream_index != stream->index) {
            av_packet_unref(packet);
            continue;
        }
        ++videoPacketCount;
        if (packet->size <= 0 || packet->pts == AV_NOPTS_VALUE ||
            packet->dts == AV_NOPTS_VALUE || packet->duration <= 0) {
            error = L"保存後検証で映像パケットの圧縮データまたは時刻を確認できません。";
            av_packet_unref(packet);
            break;
        }
        if (previousDts != AV_NOPTS_VALUE && packet->dts < previousDts) {
            error = L"保存後検証で映像DTSの単調増加を確認できません。";
            av_packet_unref(packet);
            break;
        }
        previousDts = packet->dts;

        if (verifyStart && !checkedStartPacket && (packet->flags & AV_PKT_FLAG_KEY)) {
            checkedStartPacket = true;
            const auto inspection = InspectMp4VideoPacket(stream->codecpar, packet);
            if (!inspection.valid || !inspection.singleAccessUnit || !inspection.approvedIdr) {
                error = L"保存後検証で先頭の安全なIDR圧縮データを確認できません。";
                av_packet_unref(packet);
                break;
            }
        }

        int sendResult = avcodec_send_packet(decoder, packet);
        if (sendResult == AVERROR(EAGAIN)) {
            if (!receiveFrames()) {
                av_packet_unref(packet);
                break;
            }
            sendResult = avcodec_send_packet(decoder, packet);
        }
        av_packet_unref(packet);
        if (sendResult < 0) {
            error = L"保存後検証で映像パケットをデコーダーへ渡せません: " + AvError(sendResult);
            break;
        }
        if (!receiveFrames()) break;

        if (verifyStart && sawVisibleFrame) break;
        if (videoPacketCount >= packetLimit) {
            error = verifyStart
                ? L"保存後検証で先頭映像フレームのデコード範囲を確定できません。"
                : L"保存後検証の末尾GOPが想定より長いため、安全のため検証を中止しました。";
            break;
        }
    }

    if (cancelled.load()) {
        error = L"保存後検証はキャンセルされました。";
    } else if (error.empty() && reachedEof) {
        const int flushResult = avcodec_send_packet(decoder, nullptr);
        if (flushResult < 0 && flushResult != AVERROR_EOF) {
            error = L"保存後検証で映像デコーダーを終了できません: " + AvError(flushResult);
        } else if (!receiveFrames()) {
            // receiveFrames already supplies the diagnostic.
        }
    }

    av_frame_free(&frame);
    av_packet_free(&packet);
    if (cancelled.load() || !error.empty()) return false;
    if (!videoPacketCount || !sawVisibleFrame || (verifyStart && !checkedStartPacket)) {
        error = verifyStart
            ? L"保存後検証で先頭映像フレームを正常にデコードできません。"
            : L"保存後検証でB地点直前の映像フレームを正常にデコードできません。";
        return false;
    }
    if (!verifyStart && !reachedEof) {
        error = L"保存後検証で映像末尾まで到達できません。";
        return false;
    }
    if (verifyStart && firstVisibleFramePts != AV_NOPTS_VALUE) {
        const std::int64_t initialGap = firstVisibleFramePts - presentationStart;
        if (initialGap < 0 ||
            av_rescale_q(initialGap, stream->time_base, AV_TIME_BASE_Q) > AV_TIME_BASE / 2) {
            error = L"保存後検証でA地点直後の映像フレームを確認できません。";
            return false;
        }
    }
    if (!verifyStart && (lastVisibleFramePts == AV_NOPTS_VALUE ||
        expectedLastFramePts == AV_NOPTS_VALUE ||
        lastVisibleFramePts != expectedLastFramePts)) {
        error = L"保存後検証でB地点直前の最終映像フレームが元ファイルと一致しません。";
        return false;
    }
    return true;
}

bool ValidateExportedMp4(const std::string& path,
    const AVCodecParameters* sourceVideo, const AVCodecParameters* sourceAudio,
    const AVStream* sourceVideoStream, const AVStream* sourceAudioStream,
    std::uint32_t movieTimescale, std::uint64_t targetDuration,
    std::int64_t expectedLastFrameOffset, AVRational expectedLastFrameTimeBase,
    const std::atomic_bool& cancelled, std::wstring& error) {
    InterruptState interrupt{ &cancelled };
    FormatOwner verified;
    verified.context = avformat_alloc_context();
    if (!verified.context) {
        error = L"保存後検証用のMP4領域を確保できません。";
        return false;
    }
    verified.context->interrupt_callback.callback = Interrupt;
    verified.context->interrupt_callback.opaque = &interrupt;
    int code = avformat_open_input(&verified.context, path.c_str(), nullptr, nullptr);
    if (code < 0) {
        if (cancelled.load()) error = L"保存後検証はキャンセルされました。";
        else error = L"保存したMP4を再オープンできません: " + AvError(code);
        return false;
    }
    if (!verified.context->iformat || !verified.context->iformat->name ||
        std::string(verified.context->iformat->name).find("mov") == std::string::npos) {
        error = L"保存後検証でMP4コンテナを確認できません。";
        return false;
    }

    int videoIndex = -1;
    int audioIndex = -1;
    for (unsigned int i = 0; i < verified.context->nb_streams; ++i) {
        AVStream* stream = verified.context->streams[i];
        if (!stream || !stream->codecpar) continue;
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (videoIndex >= 0) {
                error = L"保存後検証で複数の映像トラックが見つかりました。";
                return false;
            }
            videoIndex = static_cast<int>(i);
        } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (audioIndex >= 0) {
                error = L"保存後検証で複数の音声トラックが見つかりました。";
                return false;
            }
            audioIndex = static_cast<int>(i);
        } else {
            error = L"保存後検証で想定外の出力トラックが見つかりました。";
            return false;
        }
    }
    if (videoIndex < 0 || !sourceVideo ||
        verified.context->streams[videoIndex]->codecpar->codec_id != sourceVideo->codec_id ||
        verified.context->streams[videoIndex]->codecpar->width != sourceVideo->width ||
        verified.context->streams[videoIndex]->codecpar->height != sourceVideo->height ||
        (sourceVideo->profile >= 0 &&
            verified.context->streams[videoIndex]->codecpar->profile != sourceVideo->profile)) {
        error = L"保存後検証で映像コーデック情報が元ファイルと一致しません。";
        return false;
    }
    if ((sourceAudio != nullptr) != (audioIndex >= 0)) {
        error = L"保存後検証で音声トラックの有無が元ファイルと一致しません。";
        return false;
    }
    if (audioIndex >= 0) {
        const AVCodecParameters* actual = verified.context->streams[audioIndex]->codecpar;
        if (!sourceAudio || actual->codec_id != sourceAudio->codec_id ||
            actual->sample_rate != sourceAudio->sample_rate ||
            (sourceAudio->ch_layout.nb_channels > 0 &&
                av_channel_layout_compare(&actual->ch_layout, &sourceAudio->ch_layout) != 0)) {
            error = L"保存後検証で音声コーデック情報が元ファイルと一致しません。";
            return false;
        }
    }
    if (verified.context->nb_streams != (sourceAudio ? 2u : 1u)) {
        error = L"保存後検証で出力ストリーム数が想定と一致しません。";
        return false;
    }

    const AVRational movieTimeBase{ 1, static_cast<int>(movieTimescale) };
    const std::int64_t expectedDurationUs =
        av_rescale_q(static_cast<std::int64_t>(targetDuration), movieTimeBase, AV_TIME_BASE_Q);
    // The MP4 mvhd/tkhd/elst values are checked directly by
    // VerifyPatchedFile. AVFormatContext::duration is a demuxer-derived
    // aggregate and can differ because of edit-list and packet-duration
    // rounding, so it is not used as the sole exact-duration gate.

    AVStream* video = verified.context->streams[videoIndex];
    if (video->time_base.num <= 0 || video->time_base.den <= 0 ||
        video->start_time == AV_NOPTS_VALUE || video->duration <= 0) {
        error = L"保存後検証で映像の時間情報を確認できません。";
        return false;
    }
    const std::int64_t videoDuration = av_rescale_q(
        static_cast<std::int64_t>(targetDuration), movieTimeBase, video->time_base);
    if (videoDuration <= 0 ||
        video->start_time > std::numeric_limits<std::int64_t>::max() - videoDuration) {
        error = L"保存後検証で映像の再生区間が正しくありません。";
        return false;
    }
    const std::int64_t videoEnd = video->start_time + videoDuration;

    if (audioIndex >= 0) {
        AVStream* audio = verified.context->streams[audioIndex];
        if (audio->time_base.num <= 0 || audio->time_base.den <= 0 ||
            audio->start_time == AV_NOPTS_VALUE || audio->duration <= 0 ||
            !sourceAudioStream || !sourceVideoStream ||
            sourceAudioStream->start_time == AV_NOPTS_VALUE ||
            sourceVideoStream->start_time == AV_NOPTS_VALUE ||
            sourceAudioStream->time_base.num <= 0 || sourceAudioStream->time_base.den <= 0 ||
            sourceVideoStream->time_base.num <= 0 || sourceVideoStream->time_base.den <= 0) {
            error = L"保存後検証で音声の時間情報を確認できません。";
            return false;
        }
        const std::int64_t sourceDeltaUs =
            av_rescale_q(sourceAudioStream->start_time, sourceAudioStream->time_base, AV_TIME_BASE_Q) -
            av_rescale_q(sourceVideoStream->start_time, sourceVideoStream->time_base, AV_TIME_BASE_Q);
        const std::int64_t outputDeltaUs =
            av_rescale_q(audio->start_time, audio->time_base, AV_TIME_BASE_Q) -
            av_rescale_q(video->start_time, video->time_base, AV_TIME_BASE_Q);
        std::int64_t toleranceUs = 100000;
        if (sourceAudio->sample_rate > 0 && sourceAudio->frame_size > 0)
            toleranceUs = std::max<std::int64_t>(toleranceUs,
                av_rescale(sourceAudio->frame_size, AV_TIME_BASE, sourceAudio->sample_rate));
        if (sourceVideoStream->avg_frame_rate.num > 0 &&
            sourceVideoStream->avg_frame_rate.den > 0)
            toleranceUs = std::max<std::int64_t>(toleranceUs,
                av_rescale_q(2, av_inv_q(sourceVideoStream->avg_frame_rate), AV_TIME_BASE_Q));
        if (std::llabs(outputDeltaUs - sourceDeltaUs) > toleranceUs) {
            error = L"保存後検証で音声と映像の開始同期が元ファイルから変化しています。";
            return false;
        }
        const std::int64_t audioDurationUs =
            av_rescale_q(audio->duration, audio->time_base, AV_TIME_BASE_Q);
        if (audioDurationUs <= 0 || audioDurationUs > expectedDurationUs + toleranceUs) {
            error = L"保存後検証で音声の再生時間が映像区間を超えています。";
            return false;
        }
    }

    if (cancelled.load()) {
        error = L"保存後検証はキャンセルされました。";
        return false;
    }
    if (expectedLastFrameOffset == AV_NOPTS_VALUE ||
        expectedLastFrameOffset < 0 ||
        expectedLastFrameTimeBase.num <= 0 || expectedLastFrameTimeBase.den <= 0) {
        error = L"保存後検証で末尾映像フレームの期待時刻を確定できません。";
        return false;
    }
    const std::int64_t expectedOffsetInStreamTimeBase =
        av_rescale_q(expectedLastFrameOffset, expectedLastFrameTimeBase, video->time_base);
    if (expectedOffsetInStreamTimeBase == AV_NOPTS_VALUE ||
        expectedOffsetInStreamTimeBase < 0 ||
        video->start_time > std::numeric_limits<std::int64_t>::max() - expectedOffsetInStreamTimeBase) {
        error = L"保存後検証で末尾映像フレームの期待時刻を変換できません。";
        return false;
    }
    const std::int64_t expectedLastFramePts = video->start_time + expectedOffsetInStreamTimeBase;
    if (!DecodeVideoBoundary(verified.context, video, video->start_time,
        videoEnd, true, AV_NOPTS_VALUE, cancelled, error))
        return false;
    if (!DecodeVideoBoundary(verified.context, video, video->start_time,
        videoEnd, false, expectedLastFramePts, cancelled, error))
        return false;
    return true;
}
}

bool CaptureLosslessSourceIdentity(const std::wstring& path, LosslessSourceIdentity& identity)
{
    identity = LosslessSourceIdentity{};
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(file, &info) != FALSE;
    CloseHandle(file);
    if (!ok) return false;
    identity.valid = true;
    identity.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    identity.lastWrite = (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime;
    identity.volumeSerial = info.dwVolumeSerialNumber;
    identity.fileIndex = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
}

LosslessExportResult SaveMp4Lossless(const std::wstring& inputPath,
    const std::wstring& outputPath, const BoundaryPoint& start,
    const BoundaryPoint& end, const LosslessSourceIdentity& sourceIdentity,
    const std::atomic_bool& cancelled) {
    LosslessExportResult result;
    if (cancelled.load()) { result.cancelled = true; return result; }
    if (!start.valid || !end.valid || !IsValidBoundaryInterval(start, end) ||
        start.timeBase.num <= 0 || start.timeBase.den <= 0 ||
        end.timeBase.num <= 0 || end.timeBase.den <= 0) {
        result.error = L"A/B境界が正しくありません。"; return result;
    }
    if (outputPath.size() < 4 || CompareStringOrdinal(outputPath.c_str() + outputPath.size() - 4, -1, L".mp4", -1, TRUE) != CSTR_EQUAL) {
        result.error = L"保存先の拡張子は .mp4 にしてください。"; return result;
    }
    if (SamePath(inputPath, outputPath)) {
        result.error = L"元ファイルと同じ場所には保存できません。"; return result;
    }
    if (GetFileAttributesW(outputPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        result.error = L"同名のファイルが既に存在します。別の保存先を指定してください。"; return result;
    }
    PriorityRestore priority;
    FileLock sourceLock;
    if (!sourceLock.Open(inputPath, sourceIdentity)) {
        result.error = L"元ファイルを読み取り専用で確保できません。他のアプリで使用中の可能性があります。";
        return result;
    }
    std::string inPath;
    if (!ToUtf8(inputPath, inPath)) {
        result.error = L"ファイルパスをUTF-8に変換できません。"; return result;
    }
    std::wstring tempPath;
    if (!CreateTemp(outputPath, tempPath)) {
        result.error = L"一時ファイルを作成できません。保存先の空き容量とアクセス権を確認してください。";
        return result;
    }
    TempCleanup tempCleanup{ tempPath };
    const auto discard = [&]() { DeleteFileW(tempPath.c_str()); };
    std::string tempUtf8;
    if (!ToUtf8(tempPath, tempUtf8)) { discard(); result.error = L"一時ファイルのパスを変換できません。"; return result; }

    InterruptState interrupt{ &cancelled };
    FormatOwner input;
    input.context = avformat_alloc_context();
    if (!input.context) { discard(); result.error = L"FFmpegの入力領域を確保できません。"; return result; }
    input.context->interrupt_callback.callback = Interrupt;
    input.context->interrupt_callback.opaque = &interrupt;
    int code = avformat_open_input(&input.context, inPath.c_str(), nullptr, nullptr);
    if (code < 0) {
        discard(); result.cancelled = cancelled.load();
        if (!result.cancelled) result.error = L"元MP4を開けません: " + AvError(code);
        return result;
    }
    if (!input.context->iformat || !input.context->iformat->name ||
        std::string(input.context->iformat->name).find("mov") == std::string::npos) {
        discard(); result.error = L"入力ファイルは対応するMP4コンテナではありません。"; return result;
    }
    int videoIndex = -1, audioIndex = -1;
    for (unsigned int i = 0; i < input.context->nb_streams; ++i) {
        const AVStream* s = input.context->streams[i];
        if (!s || !s->codecpar) continue;
        if (s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (videoIndex >= 0) { discard(); result.error = L"複数の映像トラックは保存できません。"; return result; }
            videoIndex = static_cast<int>(i);
        } else if (s->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (audioIndex >= 0) { discard(); result.error = L"複数の音声トラックは保存できません。"; return result; }
            audioIndex = static_cast<int>(i);
        }
    }
    if (videoIndex < 0 || !SupportedVideo(input.context->streams[videoIndex]->codecpar->codec_id)) {
        discard(); result.error = L"対応していない映像トラックです。"; return result;
    }
    if (audioIndex >= 0 && !SupportedAudio(input.context->streams[audioIndex]->codecpar->codec_id)) {
        discard(); result.error = L"対応していない音声トラックです。"; return result;
    }
    AVStream* inVideo = input.context->streams[videoIndex];
    AVStream* inAudio = audioIndex >= 0 ? input.context->streams[audioIndex] : nullptr;
    if (!inVideo || !inVideo->codecpar ||
        inVideo->time_base.num <= 0 || inVideo->time_base.den <= 0 ||
        (inAudio && (!inAudio->codecpar ||
            inAudio->time_base.num <= 0 || inAudio->time_base.den <= 0))) {
        discard(); result.error = L"MP4の映像または音声ストリーム情報が不正です。"; return result;
    }
    if (inAudio && (inVideo->start_time == AV_NOPTS_VALUE ||
        inAudio->start_time == AV_NOPTS_VALUE)) {
        code = avformat_find_stream_info(input.context, nullptr);
        if (code < 0) {
            discard(); result.cancelled = cancelled.load();
            if (!result.cancelled) result.error = L"MP4の開始時刻情報を取得できません: " + AvError(code);
            return result;
        }
        inVideo = input.context->streams[videoIndex];
        inAudio = input.context->streams[audioIndex];
        if (!inVideo || !inAudio ||
            inVideo->start_time == AV_NOPTS_VALUE ||
            inAudio->start_time == AV_NOPTS_VALUE) {
            discard(); result.error = L"MP4の映像・音声の開始時刻を確認できません。"; return result;
        }
    }
    if (av_cmp_q(inVideo->time_base, start.timeBase) || av_cmp_q(inVideo->time_base, end.timeBase)) {
        discard(); result.error = L"境界検索後に映像の時間単位が変化しました。"; return result;
    }
    if (end.pts <= start.pts ||
        (start.pts < 0 && end.pts > std::numeric_limits<std::int64_t>::max() + start.pts)) {
        discard(); result.error = L"A/Bの映像時刻が正しい順序ではありません。"; return result;
    }
    const int timeBaseGcd = std::gcd(inVideo->time_base.num, inVideo->time_base.den);
    const std::int64_t movieTimescale64 = inVideo->time_base.den / timeBaseGcd;
    if (timeBaseGcd <= 0 || movieTimescale64 <= 0 ||
        movieTimescale64 > std::numeric_limits<int>::max()) {
        discard(); result.error = L"映像の時間単位をMP4の時間単位へ正確に変換できません。"; return result;
    }
    const int movieTimescale = static_cast<int>(movieTimescale64);
    const std::int64_t frameSpan = end.pts - start.pts;
    const AVRational movieTimeBase{ 1, movieTimescale };
    const std::int64_t targetDuration = av_rescale_q(frameSpan, inVideo->time_base, movieTimeBase);
    if (targetDuration <= 0 ||
        av_rescale_q(targetDuration, movieTimeBase, inVideo->time_base) != frameSpan) {
        discard(); result.error = L"B地点の時間をMP4で正確に表現できません。"; return result;
    }

    FormatOwner output;
    code = avformat_alloc_output_context2(&output.context, nullptr, "mp4", tempUtf8.c_str());
    if (code < 0 || !output.context) {
        discard(); result.error = L"MP4出力領域を作成できません: " + AvError(code); return result;
    }
    output.context->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED;
    output.context->flags |= AVFMT_FLAG_AUTO_BSF;
    av_dict_copy(&output.context->metadata, input.context->metadata, 0);
    int outIndex[2] = { -1, -1 };
    const int inIndex[2] = { videoIndex, audioIndex };
    for (int slot = 0; slot < 2; ++slot) {
        if (inIndex[slot] < 0) continue;
        AVStream* in = input.context->streams[inIndex[slot]];
        AVStream* out = avformat_new_stream(output.context, nullptr);
        if (!out) { discard(); result.error = L"出力ストリームを確保できません。"; return result; }
        code = avcodec_parameters_copy(out->codecpar, in->codecpar);
        if (code < 0) { discard(); result.error = L"コーデック情報をコピーできません: " + AvError(code); return result; }
        out->codecpar->codec_tag = 0;
        out->time_base = in->time_base;
        out->avg_frame_rate = in->avg_frame_rate;
        out->r_frame_rate = in->r_frame_rate;
        out->sample_aspect_ratio = in->sample_aspect_ratio;
        out->disposition = in->disposition;
        av_dict_copy(&out->metadata, in->metadata, 0);
        outIndex[slot] = out->index;
    }
    if (!(output.context->oformat->flags & AVFMT_NOFILE)) {
        code = avio_open(&output.context->pb, tempUtf8.c_str(), AVIO_FLAG_WRITE);
        if (code < 0) { discard(); result.error = L"一時MP4を開けません: " + AvError(code); return result; }
    }
    code = av_opt_set_int(output.context->priv_data, "movie_timescale", movieTimescale, 0);
    if (code < 0) {
        discard(); result.error = L"MP4の時間単位を設定できません: " + AvError(code); return result;
    }
    AVDictionary* options = nullptr;
    av_dict_set(&options, "use_editlist", "1", 0);
    code = avformat_write_header(output.context, &options);
    av_dict_free(&options);
    if (code < 0) { discard(); result.error = L"MP4ヘッダーを書き込めません: " + AvError(code); return result; }

    std::int64_t startShift[2] = { 0, 0 };
    for (int slot = 0; slot < 2; ++slot) {
        if (inIndex[slot] < 0) continue;
        startShift[slot] = av_rescale_q(
            start.pts, start.timeBase, output.context->streams[outIndex[slot]]->time_base);
    }

    PacketOwner packet;
    if (!packet.packet) { discard(); result.error = L"保存用パケットを確保できません。"; return result; }
    code = av_seek_frame(input.context, videoIndex, start.pts, AVSEEK_FLAG_BACKWARD);
    if (code < 0) { discard(); result.error = L"A地点へ移動できません: " + AvError(code); return result; }
    // H.264/HEVC DPB reordering is bounded to 16 pictures.
    // A presentation boundary can be displaced by at most 2*16-1
    // packets in decode order. video_delay==0 is not proof of no reorder.
    constexpr std::uint32_t kMaxPacketsAfterB = 31;
    std::int64_t lastDts[2] = { AV_NOPTS_VALUE, AV_NOPTS_VALUE };
    bool started = false;
    bool foundBFrame = false;
    bool videoEndClosed = false;
    bool bBoundarySeen = false;
    std::uint32_t packetsAfterB = 0;
    std::int64_t sourceLastVisiblePts = AV_NOPTS_VALUE;
    std::int64_t expectedLastFrameOffset = AV_NOPTS_VALUE;
    AVRational expectedLastFrameTimeBase{ 0, 1 };
    bool audioPassedEnd = audioIndex < 0;
    bool reachedEof = false;
    std::uint64_t videoPackets = 0, audioPackets = 0;

    while (!cancelled.load()) {
        if (videoEndClosed && audioPassedEnd) break;
        code = av_read_frame(input.context, packet.packet);
        if (code == AVERROR_EOF) { reachedEof = true; break; }
        if (code < 0) { result.error = L"元MP4の読み込み中にエラーが発生しました: " + AvError(code); break; }
        const int streamIndex = packet.packet->stream_index;
        const int slot = streamIndex == videoIndex ? 0 : (streamIndex == audioIndex ? 1 : -1);
        if (slot < 0) { av_packet_unref(packet.packet); continue; }
        AVStream* in = input.context->streams[streamIndex];
        AVStream* out = output.context->streams[outIndex[slot]];

        if (slot == 0) {
            if (videoEndClosed) { av_packet_unref(packet.packet); continue; }
            if (packet.packet->pts == AV_NOPTS_VALUE) { result.error = L"映像パケットのPTSを確認できません。"; break; }
            if (!started) {
                if (packet.packet->pts == start.pts && !(packet.packet->flags & AV_PKT_FLAG_KEY)) {
                    result.error = L"A地点は安全なIDRフレームではありません。A地点は変更せず保存を中止しました。";
                    break;
                }
                if (packet.packet->pts != start.pts) {
                    av_packet_unref(packet.packet); continue;
                }
                const auto check = InspectMp4VideoPacket(in->codecpar, packet.packet);
                if (!check.valid || !check.singleAccessUnit || !check.approvedIdr) {
                    result.error = L"A地点のIDRパケットを再確認できません。"; break;
                }
                started = true;
            }

            if (packet.packet->pts == end.pts)
                foundBFrame = true;
            if (av_compare_ts(packet.packet->pts, in->time_base, start.pts, start.timeBase) >= 0 &&
                av_compare_ts(packet.packet->pts, in->time_base, end.pts, end.timeBase) < 0 &&
                (sourceLastVisiblePts == AV_NOPTS_VALUE || packet.packet->pts > sourceLastVisiblePts))
                sourceLastVisiblePts = packet.packet->pts;

            const bool atOrAfterB =
                av_compare_ts(packet.packet->pts, in->time_base, end.pts, end.timeBase) >= 0;
            if (!bBoundarySeen && atOrAfterB) {
                bBoundarySeen = true;
                packet.packet->flags |= AV_PKT_FLAG_DISCARD;
            } else if (bBoundarySeen) {
                ++packetsAfterB;
                if (atOrAfterB)
                    packet.packet->flags |= AV_PKT_FLAG_DISCARD;
                if (packetsAfterB >= kMaxPacketsAfterB) {
                    videoEndClosed = true;
                    if (!foundBFrame) {
                        result.error = L"B地点と一致する映像フレームを並べ替え範囲内で確認できません。安全のため保存を中止しました。";
                        break;
                    }
                }
            }

            if (!WritePacket(output.context, packet.packet, in, out, startShift[slot], lastDts[slot], result.error)) break;
            ++videoPackets;
        } else {
            if (audioPassedEnd) { av_packet_unref(packet.packet); continue; }
            if (packet.packet->pts == AV_NOPTS_VALUE || packet.packet->duration <= 0 ||
                packet.packet->pts > std::numeric_limits<std::int64_t>::max() - packet.packet->duration) {
                result.error = L"音声パケットの時刻または長さを確認できません。"; break;
            }
            const std::int64_t packetEnd = packet.packet->pts + packet.packet->duration;
            const bool overlapsStart =
                av_compare_ts(packetEnd, in->time_base, start.pts, start.timeBase) > 0;
            const bool beforeEnd =
                av_compare_ts(packet.packet->pts, in->time_base, end.pts, end.timeBase) < 0;
            if (overlapsStart && beforeEnd) {
                if (!WritePacket(output.context, packet.packet, in, out, startShift[slot], lastDts[slot], result.error)) break;
                ++audioPackets;
                if (av_compare_ts(packetEnd, in->time_base, end.pts, end.timeBase) >= 0)
                    audioPassedEnd = true;
            } else if (!beforeEnd) {
                audioPassedEnd = true;
            }
        }
        av_packet_unref(packet.packet);
    }

    if (cancelled.load()) result.cancelled = true;
    if (!result.cancelled && result.error.empty() && !started)
        result.error = L"A地点と一致する安全なIDRパケットがありません。A地点は変更せず保存を中止しました。";
    if (!result.cancelled && result.error.empty() && started && !foundBFrame)
        result.error = L"B地点と一致する映像フレームが見つかりません。B地点は変更せず保存を中止しました。";
    if (!result.cancelled && result.error.empty() && sourceLastVisiblePts == AV_NOPTS_VALUE)
        result.error = L"B地点直前の映像フレームを特定できませんでした。保存を中止しました。";
    if (!result.cancelled && result.error.empty() && started && !videoEndClosed && !reachedEof)
        result.error = L"B地点以降の映像依存関係を確定できませんでした。保存を中止しました。";
    if (!result.cancelled && result.error.empty() && (!started || !videoPackets))
        result.error = L"保存対象の映像パケットがありません。";
    if (!result.cancelled && result.error.empty()) {
        AVStream* outputVideo = output.context->streams[outIndex[0]];
        if (!outputVideo || outputVideo->time_base.num <= 0 || outputVideo->time_base.den <= 0) {
            result.error = L"出力映像の時間単位を確認できません。";
        } else {
            expectedLastFrameTimeBase = outputVideo->time_base;
            const std::int64_t convertedLastPts =
                av_rescale_q(sourceLastVisiblePts, inVideo->time_base, outputVideo->time_base);
            if (convertedLastPts == AV_NOPTS_VALUE ||
                (startShift[0] > 0 && convertedLastPts < std::numeric_limits<std::int64_t>::min() + startShift[0]) ||
                (startShift[0] < 0 && convertedLastPts > std::numeric_limits<std::int64_t>::max() + startShift[0])) {
                result.error = L"末尾映像フレームの時刻を出力時間単位へ変換できません。";
            } else {
                expectedLastFrameOffset = convertedLastPts - startShift[0];
            }
        }
    }
    if (!result.cancelled && result.error.empty() && audioIndex >= 0 && !audioPackets)
        result.error = L"保存対象の音声パケットがありません。";
    if (!result.cancelled && result.error.empty()) {
        code = av_write_trailer(output.context);
        if (code < 0) result.error = L"MP4の終了情報を書き込めません: " + AvError(code);
    }
    if (output.context->pb && !(output.context->oformat->flags & AVFMT_NOFILE)) {
        const int closeResult = avio_closep(&output.context->pb);
        if (closeResult < 0 && result.error.empty())
            result.error = L"一時MP4を正常に閉じられません: " + AvError(closeResult);
    }
    if (output.context) {
        avformat_free_context(output.context);
        output.context = nullptr;
    }
    if (!result.cancelled && result.error.empty()) {
        std::wstring patchError;
        if (!PatchMp4PresentationDuration(tempPath,
            static_cast<std::uint32_t>(movieTimescale),
            static_cast<std::uint64_t>(targetDuration), patchError)) {
            result.error = L"MP4の再生終了位置を確定できません: " + patchError;
        }
    }
    if (!result.cancelled && result.error.empty()) {
        std::wstring validationError;
        if (!ValidateExportedMp4(tempUtf8, inVideo->codecpar,
            audioIndex >= 0 ? input.context->streams[audioIndex]->codecpar : nullptr,
            inVideo, audioIndex >= 0 ? input.context->streams[audioIndex] : nullptr,
            static_cast<std::uint32_t>(movieTimescale),
            static_cast<std::uint64_t>(targetDuration), expectedLastFrameOffset,
            expectedLastFrameTimeBase, cancelled, validationError)) {
            if (cancelled.load()) result.cancelled = true;
            else result.error = validationError.empty()
                ? L"保存後検証に失敗しました。" : validationError;
        }
    }

    if (result.cancelled || !result.error.empty() || !sourceLock.Unchanged()) {
        if (!result.cancelled && result.error.empty())
            result.error = L"保存中に元ファイルの変更を検出したため、出力を破棄しました。";
        discard();
        if (result.cancelled) result.error = L"保存をキャンセルしました。一時ファイルは破棄しました。";
        return result;
    }
    WIN32_FILE_ATTRIBUTE_DATA outputInfo{};
    if (!GetFileAttributesExW(tempPath.c_str(), GetFileExInfoStandard, &outputInfo) ||
        (outputInfo.nFileSizeHigh == 0 && outputInfo.nFileSizeLow == 0)) {
        discard(); result.error = L"保存した一時ファイルを確認できないか、空のファイルです。"; return result;
    }
    if (!MoveFileW(tempPath.c_str(), outputPath.c_str())) {
        discard(); result.error = L"完成ファイル名へ変更できません。既存ファイルを上書きしないため保存を中止しました。";
        return result;
    }
    result.success = true;
    return result;
}