#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct VideoFrame
{
    int width = 0;
    int height = 0;
    bool fullRange = false;
    bool bt709 = false;
    std::vector<uint8_t> y;
    std::vector<uint8_t> u;
    std::vector<uint8_t> v;
};

bool ProbeMp4File(
    const std::wstring& path,
    const std::atomic_bool& cancelled,
    std::wstring& summary,
    std::wstring& error,
    VideoFrame& firstFrame,
    double& durationSeconds);
