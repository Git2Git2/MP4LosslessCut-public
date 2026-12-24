#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

#include "media_probe.h"
#include "navigation_logic.h"

struct NavigationResult
{
    std::uint64_t generation = 0;
    bool success = false;
    bool internalError = false;
    double seconds = 0.0;
    VideoFrame frame;
    std::wstring error;
};

class NavigationWorker
{
public:
    NavigationWorker() = default;
    ~NavigationWorker();
    NavigationWorker(const NavigationWorker&) = delete;
    NavigationWorker& operator=(const NavigationWorker&) = delete;

    void CancelAndJoin();
    bool Start(const std::wstring& path, double currentSeconds,
        NavigationKind kind, HWND notifyWindow, UINT completedMessage,
        std::uint64_t generation, std::wstring& error);

private:
    void Run(std::unique_ptr<NavigationResult> result, std::wstring path,
        double currentSeconds, NavigationKind kind, HWND notifyWindow,
        UINT completedMessage, std::uint64_t generation);
    std::thread worker_;
    std::atomic_bool cancelled_{ false };
};
