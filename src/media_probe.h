#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <memory>

struct AVFrame;
class VideoRenderer;

constexpr int kMaxVideoWidth = 3840;
constexpr int kMaxVideoHeight = 2160;

inline bool IsSupportedFrameSize(int width, int height) noexcept
{
    return width > 0 && height > 0 &&
        width <= kMaxVideoWidth && height <= kMaxVideoHeight;
}

struct VideoFrame
{
    int width = 0;
    int height = 0;
    bool fullRange = false;
    bool bt709 = false;
    bool timestampValid = false;
    std::int64_t pts = 0;
    int timeBaseNum = 0;
    int timeBaseDen = 1;
    double seconds = 0.0;
    std::shared_ptr<AVFrame> decodedFrame;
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
    bool d3d11 = false;
    void* d3d11Texture = nullptr;
    std::uint32_t d3d11ArraySlice = 0;
    bool timestampValid = false;
    std::int64_t pts = 0;
    int timeBaseNum = 0;
    int timeBaseDen = 1;
    double seconds = 0.0;
    const uint8_t* planes[3]{};
    int strides[3]{};
};

bool ProbeMp4File(
    const std::wstring& path,
    const std::atomic_bool& cancelled,
    std::wstring& error,
    VideoRenderer* renderer,
    VideoFrame& firstFrame,
    double& durationSeconds);
