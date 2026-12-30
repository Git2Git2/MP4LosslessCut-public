#pragma once

#include <windows.h>
#include <mutex>

#include "video_renderer.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

namespace
{
    inline void LockSharedD3D11(void* opaque)
    {
        static_cast<std::recursive_mutex*>(opaque)->lock();
    }

    inline void UnlockSharedD3D11(void* opaque)
    {
        static_cast<std::recursive_mutex*>(opaque)->unlock();
    }
}

inline AVBufferRef* CreateSharedD3D11Device(VideoRenderer* renderer)
{
    if (!renderer || !renderer->D3D11VideoSupportEnabled() ||
        !renderer->D3D11Device())
        return nullptr;
    AVBufferRef* reference = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!reference) return nullptr;
    auto* deviceContext = reinterpret_cast<AVHWDeviceContext*>(reference->data);
    auto* d3dContext = static_cast<AVD3D11VADeviceContext*>(deviceContext->hwctx);
    ID3D11Device* device = renderer->D3D11Device();
    device->AddRef();
    d3dContext->device = device;
    d3dContext->lock = LockSharedD3D11;
    d3dContext->unlock = UnlockSharedD3D11;
    d3dContext->lock_ctx = &renderer->D3D11Mutex();
    d3dContext->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    if (av_hwdevice_ctx_init(reference) < 0) {
        av_buffer_unref(&reference);
        return nullptr;
    }
    return reference;
}
