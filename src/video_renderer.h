#pragma once
#include <windows.h>
#include <d3d11.h>
#include <memory>
#include <mutex>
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
    bool SetD3D11Frame(ID3D11Texture2D* texture, UINT arraySlice,
        int width, int height, bool fullRange, bool bt709, std::wstring& error);
    void Resize();
    void ClearFrame();
    void ReleaseFrameResources();
    void TrimD3D11ViewCache();
    void Render();

    // The device is owned by the renderer. Callers sharing it must AddRef
    // before storing it beyond the renderer's lifetime.
    ID3D11Device* D3D11Device() const noexcept;
    bool D3D11VideoSupportEnabled() const noexcept;
    std::recursive_mutex& D3D11Mutex() noexcept;

private:
    bool SetFrameLocked(const VideoFrameView& frame, std::wstring& error);
    void RenderLocked();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};