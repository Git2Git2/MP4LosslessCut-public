#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

extern "C" {
#include <libavcodec/codec_par.h>
#include <libavutil/rational.h>
}

#include "media_probe.h"
#include "packet_queue.h"
#include "playback_start_gate.h"

class VideoRenderer;

class VideoPlayback
{
public:
    VideoPlayback() = default;
    ~VideoPlayback();
    VideoPlayback(const VideoPlayback&) = delete;
    VideoPlayback& operator=(const VideoPlayback&) = delete;

    bool Start(PacketQueue* packets, const AVCodecParameters* parameters,
        AVRational timeBase, std::int64_t streamStartTimestamp,
        HWND notifyWindow, UINT frameMessage,
        const std::atomic<double>* audioClock,
        const std::atomic_bool* audioClockActive, double startSeconds,
        PlaybackStartGate& startGate, VideoRenderer* renderer, std::wstring& error);
    void TogglePause();
    void NotifyAudioClockChanged();
    void RequestStop();
    void Join();
    void Stop();
    void FramePresented(bool success = true);
    const VideoFrameView* PendingFrameView();
    double PositionSeconds() const { return positionSeconds_.load(); }
    void SetPositionSeconds(double seconds) { positionSeconds_.store(seconds); }

private:
    void Run(PacketQueue* packets, const AVCodecParameters* parameters,
        AVRational timeBase, std::int64_t streamStartTimestamp,
        double startSeconds, VideoRenderer* renderer);
    std::thread worker_;
    HWND notifyWindow_ = nullptr;
    UINT frameMessage_ = 0;
    std::atomic_bool stopping_{ false };
    std::atomic<double> positionSeconds_{ 0.0 };
    std::mutex mutex_;
    std::condition_variable condition_;
    std::uint64_t audioClockGeneration_ = 0;
    bool paused_ = false;
    bool waitingForFrame_ = false;
    bool framePresentationFailed_ = false;
    VideoFrameView currentFrameView_;
    const std::atomic<double>* audioClock_ = nullptr;
    const std::atomic_bool* audioClockActive_ = nullptr;
    double audioClockOrigin_ = 0.0;
    PlaybackStartGate* startGate_ = nullptr;
    PacketQueue* packets_ = nullptr;
};
