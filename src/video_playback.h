#pragma once
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#include "media_probe.h"
#include "playback_start_gate.h"

class VideoRenderer;

class VideoPlayback
{
public:
    VideoPlayback() = default;
    ~VideoPlayback();
    VideoPlayback(const VideoPlayback&) = delete;
    VideoPlayback& operator=(const VideoPlayback&) = delete;

    bool Start(const std::wstring& path, HWND notifyWindow, UINT frameMessage,
        const std::atomic<double>* audioClock,
        const std::atomic_bool* audioClockActive, double startSeconds,
        PlaybackStartGate* startGate, VideoRenderer* renderer, std::wstring& error);
    void TogglePause();
    void Stop();
    void FramePresented(bool success = true);
    const VideoFrameView* PendingFrameView();
    double PositionSeconds() const { return positionSeconds_.load(); }
    void SetPositionSeconds(double seconds) { positionSeconds_.store(seconds); }

private:
    void Run(std::string utf8Path, double startSeconds, VideoRenderer* renderer);
    std::thread worker_;
    HWND notifyWindow_ = nullptr;
    UINT frameMessage_ = 0;
    std::atomic_bool stopping_{ false };
    std::atomic<double> positionSeconds_{ 0.0 };
    std::mutex mutex_;
    std::condition_variable condition_;
    bool paused_ = false;
    bool waitingForFrame_ = false;
    bool framePresentationFailed_ = false;
    VideoFrameView currentFrameView_;
    const std::atomic<double>* audioClock_ = nullptr;
    const std::atomic_bool* audioClockActive_ = nullptr;
    double audioClockOrigin_ = 0.0;
    PlaybackStartGate* startGate_ = nullptr;
};
