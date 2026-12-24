#pragma once
#include <atomic>
#include <string>
#include <thread>

#include "playback_start_gate.h"

class AudioPlayback
{
public:
    AudioPlayback() = default;
    ~AudioPlayback();
    AudioPlayback(const AudioPlayback&) = delete;
    AudioPlayback& operator=(const AudioPlayback&) = delete;

    bool Start(const std::wstring& path, double startSeconds,
        PlaybackStartGate* startGate, std::wstring& error);
    void TogglePause();
    void Stop();
    const std::atomic<double>* ClockSource() const { return &clockSeconds_; }
    const std::atomic_bool* ClockActiveSource() const { return &clockActive_; }

private:
    void Run(std::wstring path, double startSeconds);
    std::thread worker_;
    std::atomic_bool stopping_{ false };
    std::atomic_bool paused_{ false };
    std::atomic<double> clockSeconds_{ 0.0 };
    std::atomic_bool clockActive_{ false };
    PlaybackStartGate* startGate_ = nullptr;
};
