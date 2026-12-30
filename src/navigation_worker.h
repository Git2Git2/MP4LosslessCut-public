#pragma once

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "media_probe.h"
#include "navigation_logic.h"
#include "d3d11_decoder.h"

struct AVFrame;
struct AVPacket;

struct NavigationResult
{
    std::uint64_t generation = 0;
    std::uint64_t requestId = 0;
    bool success = false;
    bool internalError = false;
    double seconds = 0.0;
    VideoFrame frame;
    std::shared_ptr<AVFrame> avFrame;
    std::wstring error;
};

class NavigationWorker
{
public:
    NavigationWorker();
    ~NavigationWorker();
    NavigationWorker(const NavigationWorker&) = delete;
    NavigationWorker& operator=(const NavigationWorker&) = delete;

    void AcknowledgeResult(std::uint64_t requestId) noexcept;
    void CancelAndJoin();
    bool HasSession() const noexcept { return sessionReady_.load(); }
    bool Start(const std::wstring& path, double currentSeconds,
        NavigationKind kind, HWND notifyWindow, UINT completedMessage,
        std::uint64_t generation, VideoRenderer* renderer, std::wstring& error);

private:
    struct Request
    {
        std::wstring path;
        double currentSeconds = 0.0;
        NavigationKind kind = NavigationKind::NextFrame;
        HWND notifyWindow = nullptr;
        UINT completedMessage = 0;
        std::uint64_t generation = 0;
        std::uint64_t requestId = 0;
        std::unique_ptr<NavigationResult> result;
    };

    void Run() noexcept;
    std::unique_ptr<NavigationResult> ProcessRequest(Request request, AVPacket* packet, AVFrame* frame,
        std::unique_ptr<AVFrame, void(*)(AVFrame*)>& lastFrame);
    std::thread worker_;
    std::unique_ptr<class DecoderSession> format_;
    VideoRenderer* renderer_ = nullptr;
    SharedD3D11DecoderState hardwareState_;
    std::atomic_bool cancelled_{ false };
    std::atomic_bool sessionReady_{ false };
    std::atomic_bool workerRunning_{ false };
    std::mutex mutex_;
    std::condition_variable condition_;
    Request pendingRequest_;
    bool requestPending_ = false;
    bool awaitingAck_ = false;
    bool stopRequested_ = false;
    std::uint64_t awaitingAckId_ = 0;
    std::uint64_t nextRequestId_ = 1;
    std::wstring sessionPath_;
    bool cursorValid_ = false;
    std::int64_t cursorUs_ = 0;
};
