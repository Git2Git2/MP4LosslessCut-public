#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <condition_variable>
#include <mutex>

extern "C" {
#include <libavcodec/codec_par.h>
#include <libavutil/rational.h>
}

#include "packet_queue.h"
#include "playback_start_gate.h"

class VideoPlayback;

class AudioPlayback
{
public:
    AudioPlayback() = default;
    ~AudioPlayback();
    AudioPlayback(const AudioPlayback&) = delete;
    AudioPlayback& operator=(const AudioPlayback&) = delete;

    bool Start(PacketQueue* packets, const AVCodecParameters* parameters,
        AVRational timeBase, std::int64_t streamStartTimestamp,
        double startSeconds, PlaybackStartGate& startGate,
        VideoPlayback* videoPlayback, std::wstring& error);
    void TogglePause();
    void RequestStop();
    void Join();
    void Stop();
    const std::atomic<double>* ClockSource() const { return &clockSeconds_; }
    const std::atomic_bool* ClockActiveSource() const { return &clockActive_; }

private:
    void Run(PacketQueue* packets, const AVCodecParameters* parameters,
        AVRational timeBase, std::int64_t streamStartTimestamp, double startSeconds);
    std::thread worker_;
    std::atomic_bool stopping_{ false };
    std::atomic_bool paused_{ false };
    std::mutex pauseMutex_;
    std::condition_variable pauseCondition_;
    std::atomic<double> clockSeconds_{ 0.0 };
    std::atomic_bool clockActive_{ false };
    PlaybackStartGate* startGate_ = nullptr;
    VideoPlayback* videoPlayback_ = nullptr;
    PacketQueue* packets_ = nullptr;
    HANDLE controlEvent_ = nullptr;
};
