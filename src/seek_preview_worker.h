#pragma once

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

#include "media_probe.h"

struct SeekPreviewResult
{
    std::uint64_t serial = 0;
    double seconds = 0.0;
    VideoFrame frame;
    std::uint64_t requestStartedNs = 0;
    double seekMs = 0.0;
    double decodeMs = 0.0;
    double copyMs = 0.0;
    std::uint64_t framesDecoded = 0;
    bool diagnosticClick = false;
    bool hardwareAccelerated = false;
};

class SeekPreviewWorker
{
public:
    SeekPreviewWorker() = default;
    ~SeekPreviewWorker();
    SeekPreviewWorker(const SeekPreviewWorker&) = delete;
    SeekPreviewWorker& operator=(const SeekPreviewWorker&) = delete;

    bool Start(const std::wstring& path, HWND notifyWindow, UINT message,
        std::wstring& error);
    void Request(double seconds, std::uint64_t serial, bool interruptActive = false);
    void Stop();

private:
    void Run(std::wstring path);
    std::thread worker_;
    std::atomic_bool stopping_{ false };
    std::atomic_bool cancelActive_{ false };
    std::atomic_bool requestActive_{ false };
    std::atomic<double> activeTargetSeconds_{ 0.0 };
    std::atomic<std::uint64_t> latestSerial_{ 0 };
    std::mutex mutex_;
    std::condition_variable condition_;
    bool pending_ = false;
    double requestedSeconds_ = 0.0;
    std::uint64_t requestedSerial_ = 0;
    std::uint64_t requestedAtNs_ = 0;
    bool requestedDiagnostic_ = false;
    HWND notifyWindow_ = nullptr;
    UINT message_ = 0;
};
