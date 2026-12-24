#pragma once
#include <windows.h>
#include <memory>
#include "media_probe.h"

class VideoRenderer
{
public:
    VideoRenderer();
    ~VideoRenderer();
    VideoRenderer(const VideoRenderer&) = delete;
    VideoRenderer& operator=(const VideoRenderer&) = delete;

    bool Initialize(HWND window, std::wstring& error);
    bool SetFrame(const VideoFrame& frame, std::wstring& error);
    bool SetFrame(const VideoFrameView& frame, std::wstring& error);
    void Resize();
    void ClearFrame();
    void ReleaseFrameResources();
    void Render();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
