#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <atomic>
#include <string>
#include <mutex>
#include <thread>
#include <windows.h>

#include "audio_playback.h"
#include "video_playback.h"

class VideoRenderer;

// Owns the single input context and routes ref-counted packets to the two
// independent decoder workers.
class PlaybackSession
{
public:
    PlaybackSession() = default;
    ~PlaybackSession();
    PlaybackSession(const PlaybackSession&) = delete;
    PlaybackSession& operator=(const PlaybackSession&) = delete;

    bool Start(const std::wstring& path, HWND notifyWindow, UINT frameMessage,
        double startSeconds, PlaybackStartGate& startGate,
        VideoRenderer* renderer, std::wstring& error);
    void TogglePause();
    void Stop();
    void FramePresented(bool success = true) { video_.FramePresented(success); }
    const VideoFrameView* PendingFrameView() { return video_.PendingFrameView(); }
    double PositionSeconds() const { return video_.PositionSeconds(); }
    void SetPositionSeconds(double seconds) { video_.SetPositionSeconds(seconds); }
    const std::atomic<double>* ClockSource() const { return audio_.ClockSource(); }
    const std::atomic_bool* ClockActiveSource() const { return audio_.ClockActiveSource(); }

private:
    void Run(std::wstring path, HWND notifyWindow, UINT frameMessage,
        double startSeconds, PlaybackStartGate& startGate, VideoRenderer* renderer);

    std::thread worker_;
    std::atomic_bool stopping_{ false };
    std::mutex lifecycleMutex_;
    PacketQueue audioPackets_;
    PacketQueue videoPackets_;
    bool audioQueueEventReady_ = false;
    AudioPlayback audio_;
    VideoPlayback video_;
};
