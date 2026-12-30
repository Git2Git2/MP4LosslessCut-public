#pragma once

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <memory>
#include <string>
#include <thread>

#include "media_probe.h"

struct AVFrame;
class VideoRenderer;

struct SeekPreviewResult
{
    std::uint64_t serial = 0;
    bool success = true;
    bool workerFailed = false;
    double seconds = 0.0;
    VideoFrame frame;
    std::shared_ptr<AVFrame> gpuFrame;
    std::shared_ptr<AVFrame> cpuFrame;
};

class SeekPreviewWorker
{
public:
    SeekPreviewWorker() = default;
    ~SeekPreviewWorker();
    SeekPreviewWorker(const SeekPreviewWorker&) = delete;
    SeekPreviewWorker& operator=(const SeekPreviewWorker&) = delete;

    bool Start(const std::wstring& path, HWND notifyWindow, UINT message,
        VideoRenderer* renderer, std::wstring& error);
    void AcknowledgeFrame(std::uint64_t serial);
    void Request(double seconds, std::uint64_t serial, bool interruptActive = false);
    void Stop();

private:
    void Run(std::wstring path) noexcept;
    void RunImpl(std::wstring path);
    std::thread worker_;
    std::atomic_bool stopping_{ false };
    std::atomic_bool cancelActive_{ false };
    bool requestActive_ = false;
    double activeTargetSeconds_ = 0.0;
    std::atomic<std::uint64_t> latestSerial_{ 0 };
    std::mutex mutex_;
    std::condition_variable condition_;
    bool pending_ = false;
    double requestedSeconds_ = 0.0;
    std::uint64_t requestedSerial_ = 0;
    HWND notifyWindow_ = nullptr;
    UINT message_ = 0;
    VideoRenderer* renderer_ = nullptr;
    bool waitingForPresentation_ = false;
    std::uint64_t waitingPresentationSerial_ = 0;
};
