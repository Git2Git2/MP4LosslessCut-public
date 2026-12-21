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

// Non-owning view used only while the playback worker waits for UI presentation.
// The pointed-to FFmpeg frame remains referenced until FramePresented().
struct VideoFrameView
{
    int width = 0;
    int height = 0;
    bool fullRange = false;
    bool bt709 = false;
    const uint8_t* planes[3]{};
    int strides[3]{};
};

bool ProbeMp4File(
    const std::wstring& path,
    const std::atomic_bool& cancelled,
    std::wstring& summary,
    std::wstring& error,
    VideoFrame& firstFrame,
    double& durationSeconds);
