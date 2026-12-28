#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "playback_session.h"
#include "video_renderer.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
}

#include <cstdint>
#include <utility>

namespace
{
    int InterruptPlaybackIo(void* opaque) noexcept
    {
        const auto* stopping = static_cast<const std::atomic_bool*>(opaque);
        return stopping && stopping->load() ? 1 : 0;
    }

    std::string ToUtf8Path(const std::wstring& path)
    {
        const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (size <= 1) return {};
        std::string result(static_cast<std::size_t>(size), '\0');
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, result.data(), size, nullptr, nullptr))
            return {};
        result.pop_back();
        return result;
    }

    struct FormatOwner
    {
        AVFormatContext* value = nullptr;
        ~FormatOwner() { if (value) avformat_close_input(&value); }
    };

    struct CodecParametersOwner
    {
        AVCodecParameters* value = avcodec_parameters_alloc();
        ~CodecParametersOwner() { avcodec_parameters_free(&value); }
    };

    struct PacketOwner
    {
        AVPacket* value = av_packet_alloc();
        ~PacketOwner() { av_packet_free(&value); }
    };

    bool CopyCodecParameters(AVCodecParameters* destination,
        const AVCodecParameters* source)
    {
        return destination && source &&
            avcodec_parameters_copy(destination, source) >= 0;
    }
}

PlaybackSession::~PlaybackSession()
{
    Stop();
}

bool PlaybackSession::Start(const std::wstring& path, HWND notifyWindow,
    UINT frameMessage, double startSeconds, PlaybackStartGate* startGate,
    VideoRenderer* renderer, std::wstring& error)
{
    Stop();
    if (path.empty()) {
        error = L"動画ファイルのパスが空です。";
        return false;
    }

    audioPackets_.Reset();
    videoPackets_.Reset();
    stopping_.store(false);

    try {
        worker_ = std::thread(&PlaybackSession::Run, this, path,
            notifyWindow, frameMessage, startSeconds, startGate, renderer);
    } catch (...) {
        stopping_.store(true);
        error = L"共有再生スレッドを開始できません。";
        return false;
    }
    return true;
}

void PlaybackSession::TogglePause()
{
    audio_.TogglePause();
    video_.TogglePause();
}

void PlaybackSession::Stop()
{
    stopping_.store(true);
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        audioPackets_.Close(true);
        videoPackets_.Close(true);
        audio_.RequestStop();
        video_.RequestStop();
    }
    if (worker_.joinable())
        worker_.join();
    audio_.Join();
    video_.Join();
}

void PlaybackSession::Run(std::wstring path, HWND notifyWindow,
    UINT frameMessage, double startSeconds, PlaybackStartGate* startGate,
    VideoRenderer* renderer)
{
    struct StartupStatus
    {
        PlaybackStartGate* gate = nullptr;
        bool completed = false;
        ~StartupStatus()
        {
            if (gate && !completed) {
                gate->audioAvailable.store(false);
                gate->audioReady.store(true);
                gate->videoFailed.store(true);
                gate->videoReady.store(true);
            }
        }
    } startup{ startGate };

    try {
        const std::string utf8 = ToUtf8Path(path);
        if (utf8.empty())
            return;

        FormatOwner format;
        format.value = avformat_alloc_context();
        if (!format.value)
            return;
        format.value->interrupt_callback.callback = InterruptPlaybackIo;
        format.value->interrupt_callback.opaque = &stopping_;

        if (avformat_open_input(&format.value, utf8.c_str(), nullptr, nullptr) < 0)
            return;
        if (stopping_.load() || avformat_find_stream_info(format.value, nullptr) < 0)
            return;
        if (stopping_.load())
            return;

        const int videoIndex = av_find_best_stream(format.value,
            AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (videoIndex < 0)
            return;
        const int audioIndex = av_find_best_stream(format.value,
            AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);

        AVStream* videoStream = format.value->streams[videoIndex];
        AVStream* audioStream = audioIndex >= 0
            ? format.value->streams[audioIndex] : nullptr;

        if (startSeconds > 0.0) {
            const int64_t target = static_cast<int64_t>(startSeconds * AV_TIME_BASE);
            if (av_seek_frame(format.value, -1, target, AVSEEK_FLAG_BACKWARD) < 0)
                return;
        }
        if (stopping_.load())
            return;

        for (unsigned int i = 0; i < format.value->nb_streams; ++i) {
            const bool selected = static_cast<int>(i) == videoIndex ||
                static_cast<int>(i) == audioIndex;
            if (format.value->streams[i])
                format.value->streams[i]->discard = selected
                    ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
        }

        CodecParametersOwner videoParameters;
        CodecParametersOwner audioParameters;
        if (!CopyCodecParameters(videoParameters.value, videoStream->codecpar))
            return;
        if (audioStream &&
            !CopyCodecParameters(audioParameters.value, audioStream->codecpar))
            audioStream = nullptr;

        PacketOwner packet;
        if (!packet.value)
            return;

        bool audioEnabled = audioStream != nullptr;
        {
            std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
            if (stopping_.load())
                return;

            if (audioEnabled) {
                std::wstring audioError;
                if (!audio_.Start(&audioPackets_, audioParameters.value,
                    audioStream->time_base,
                    audioStream->start_time != AV_NOPTS_VALUE ? audioStream->start_time : 0,
                    startSeconds, startGate, audioError)) {
                    audioEnabled = false;
                    if (startGate) {
                        startGate->audioAvailable.store(false);
                        startGate->audioReady.store(true);
                    }
                }
            } else if (startGate) {
                startGate->audioAvailable.store(false);
                startGate->audioReady.store(true);
            }

            std::wstring videoError;
            if (!video_.Start(&videoPackets_, videoParameters.value,
                videoStream->time_base,
                videoStream->start_time != AV_NOPTS_VALUE ? videoStream->start_time : 0,
                notifyWindow, frameMessage, audio_.ClockSource(),
                audio_.ClockActiveSource(), startSeconds, startGate, renderer, videoError)) {
                if (startGate) {
                    startGate->videoFailed.store(true);
                    startGate->videoReady.store(true);
                }
                audioPackets_.Close(true);
                audio_.RequestStop();
                audio_.Join();
                return;
            }
            startup.completed = true;
        }

        // Queue limits are deliberately fixed and bounded. A single packet may
        // exceed the byte target when the queue is empty; it is never copied.
        constexpr std::size_t kAudioQueueBytes = 1u * 1024u * 1024u;
        constexpr std::size_t kAudioQueuePackets = 512;
        constexpr std::size_t kVideoQueueBytes = 8u * 1024u * 1024u;
        constexpr std::size_t kVideoQueuePackets = 512;

        while (!stopping_.load()) {
            const int readResult = av_read_frame(format.value, packet.value);
            if (readResult < 0) {
                if (readResult != AVERROR_EOF)
                    OutputDebugStringW(L"MP4LosslessCut: shared playback input read failed.\n");
                break;
            }

            bool queued = true;
            if (packet.value->stream_index == audioIndex) {
                if (audioEnabled) {
                    queued = audioPackets_.Push(packet.value, stopping_,
                        kAudioQueueBytes, kAudioQueuePackets);
                    if (!queued && startGate && startGate->audioReady.load() &&
                        !startGate->audioAvailable.load())
                        queued = true;
                }
            } else if (packet.value->stream_index == videoIndex) {
                queued = videoPackets_.Push(packet.value, stopping_,
                    kVideoQueueBytes, kVideoQueuePackets);
            }
            av_packet_unref(packet.value);
            if (!queued)
                break;
        }

        if (stopping_.load()) {
            audioPackets_.Close(true);
            videoPackets_.Close(true);
            audio_.RequestStop();
            video_.RequestStop();
        } else {
            audioPackets_.Close(false);
            videoPackets_.Close(false);
        }

        audio_.Join();
        video_.Join();
    } catch (...) {
        audioPackets_.Close(true);
        videoPackets_.Close(true);
        audio_.RequestStop();
        video_.RequestStop();
        audio_.Join();
        video_.Join();
        OutputDebugStringW(L"MP4LosslessCut: shared playback worker failed.\n");
    }
}
