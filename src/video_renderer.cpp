#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include "video_renderer.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

namespace
{
    void RendererDiagnostic(const wchar_t* message)
    {
#if defined(MP4LOSSLESSCUT_VERBOSE_RENDER_DIAGNOSTICS)
        wchar_t temp[MAX_PATH]{};
        const DWORD n = GetTempPathW(MAX_PATH, temp);
        if (!n || n >= MAX_PATH) return;
        std::wstring path = temp;
        path += L"MP4LosslessCut-diagnostic.log";
        HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        SYSTEMTIME now{}; GetLocalTime(&now);
        wchar_t line[512]{};
        const int count = swprintf_s(line, _countof(line),
            L"%04u-%02u-%02u %02u:%02u:%02u  RENDERER: %s\r\n",
            now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
            now.wSecond, message);
        if (count > 0) { DWORD written = 0; WriteFile(file, line,
            static_cast<DWORD>(count * sizeof(wchar_t)), &written, nullptr); }
        CloseHandle(file);
#else
        (void)message;
#endif
    }
}

namespace
{
    const char* kVertexShader = R"(
struct VSOut { float4 position : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut main(uint id : SV_VertexID)
{
    VSOut o;
    float2 p[3] = { float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0) };
    float2 t[3] = { float2(0.0, 1.0), float2(0.0, -1.0), float2(2.0, 1.0) };
    o.position = float4(p[id], 0.0, 1.0);
    o.uv = t[id];
    return o;
})";

    const char* kPixelShader = R"(
Texture2DArray texY : register(t0);
Texture2DArray texUV : register(t1);
SamplerState sampleLinear : register(s0);
cbuffer ColorInfo : register(b0) { float4 colorInfo; };
float4 main(float4 position : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET
{
    float3 arrayUv = float3(uv * colorInfo.zw, 0.0);
    float y = texY.Sample(sampleLinear, arrayUv).r;
    float2 chroma = texUV.Sample(sampleLinear, arrayUv).rg;
    float u = chroma.r - 0.5;
    float v = chroma.g - 0.5;
    if (colorInfo.x < 0.5) {
        y = (y - 16.0 / 255.0) * (255.0 / 219.0);
        u *= 255.0 / 224.0;
        v *= 255.0 / 224.0;
    }
    float3 rgb;
    if (colorInfo.y > 0.5) {
        rgb.r = y + 1.5748 * v;
        rgb.g = y - 0.1873 * u - 0.4681 * v;
        rgb.b = y + 1.8556 * u;
    } else {
        rgb.r = y + 1.4020 * v;
        rgb.g = y - 0.344136 * u - 0.714136 * v;
        rgb.b = y + 1.7720 * u;
    }
    return float4(saturate(rgb), 1.0);
})";

    bool CompileShader(const char* source, const char* target, ComPtr<ID3DBlob>& blob, std::wstring& error)
    {
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = D3DCompile(source, strlen(source), nullptr, nullptr, nullptr,
            "main", target, D3DCOMPILE_ENABLE_STRICTNESS, 0, &blob, &errors);
        if (FAILED(hr)) {
            error = L"D3D11シェーダーを作成できません。";
            if (errors && errors->GetBufferPointer()) {
                const char* message = static_cast<const char*>(errors->GetBufferPointer());
                error += L" ";
                while (*message) error.push_back(static_cast<unsigned char>(*message++));
            }
            return false;
        }
        return true;
    }
}

struct VideoRenderer::Impl
{
    HWND window = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swapChain;
    ComPtr<ID3D11RenderTargetView> renderTarget;
    ComPtr<ID3D11VertexShader> vertexShader;
    ComPtr<ID3D11PixelShader> pixelShader;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> colorBuffer;
    struct Nv12ViewCacheEntry {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> yView;
        ComPtr<ID3D11ShaderResourceView> uvView;
        D3D11_TEXTURE2D_DESC textureDesc{};
        UINT arraySlice = 0;
    };
    std::array<Nv12ViewCacheEntry, 32> nv12ViewCache{};
    size_t nextNv12CacheEntry = 0;
    ComPtr<ID3D11ShaderResourceView> activeNv12YView;
    ComPtr<ID3D11ShaderResourceView> activeNv12UvView;
    ComPtr<ID3D11Texture2D> retainedNv12Texture;
    ComPtr<ID3D11ShaderResourceView> retainedNv12YView;
    ComPtr<ID3D11ShaderResourceView> retainedNv12UvView;
    float colorConstants[4]{};
    bool colorConstantsValid = false;
    int frameWidth = 0;
    int frameHeight = 0;
    bool initialized = false;
    bool videoSupportEnabled = false;
    std::recursive_mutex d3dMutex;

    void UpdateColorConstants(const float* values)
    {
        bool changed = !colorConstantsValid;
        for (int i = 0; i < 4 && !changed; ++i)
            changed = colorConstants[i] != values[i];
        if (!changed)
            return;
        context->UpdateSubresource(colorBuffer.Get(), 0, nullptr, values, 0, 0);
        for (int i = 0; i < 4; ++i)
            colorConstants[i] = values[i];
        colorConstantsValid = true;
    }

    void ReleaseTarget()
    {
        if (context) context->OMSetRenderTargets(0, nullptr, nullptr);
        renderTarget.Reset();
    }

    bool CreateTarget()
    {
        ComPtr<ID3D11Texture2D> backBuffer;
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return false;
        return SUCCEEDED(device->CreateRenderTargetView(backBuffer.Get(), nullptr, &renderTarget));
    }
};

VideoRenderer::VideoRenderer() : impl_(std::make_unique<Impl>()) {}
VideoRenderer::~VideoRenderer() = default;

bool VideoRenderer::Initialize(HWND window, std::wstring& error)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->d3dMutex);
    impl_->window = window;
    RECT rc{};
    GetClientRect(window, &rc);
    UINT width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    UINT height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferDesc.Width = width;
    sd.BufferDesc.Height = height;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.OutputWindow = window;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL obtained{};
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        &sd, &impl_->swapChain, &impl_->device, &obtained, &impl_->context);
    impl_->videoSupportEnabled = SUCCEEDED(hr);
    if (FAILED(hr)) {
        impl_->swapChain.Reset();
        impl_->context.Reset();
        impl_->device.Reset();
        impl_->videoSupportEnabled = false;
        error = L"D3D11 VIDEO_SUPPORT対応デバイスを初期化できません。";
        return false;
    }

    ComPtr<ID3DBlob> vs, ps;
    if (!CompileShader(kVertexShader, "vs_4_0", vs, error) ||
        !CompileShader(kPixelShader, "ps_4_0", ps, error))
        return false;
    if (FAILED(impl_->device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &impl_->vertexShader)) ||
        FAILED(impl_->device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &impl_->pixelShader))) {
        error = L"D3D11シェーダーを初期化できません。";
        return false;
    }

    D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(impl_->device->CreateSamplerState(&samplerDesc, &impl_->sampler))) {
        error = L"D3D11サンプラーを初期化できません.";
        return false;
    }

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 16;
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(impl_->device->CreateBuffer(&cb, nullptr, &impl_->colorBuffer)) ||
        !impl_->CreateTarget()) {
        error = L"D3D11描画領域を作成できません。";
        return false;
    }
    impl_->colorConstantsValid = false;
    impl_->initialized = true;
    RenderLocked();
    return true;
}

bool VideoRenderer::SetD3D11Frame(ID3D11Texture2D* texture, UINT arraySlice,
    int width, int height, bool fullRange, bool bt709, std::wstring& error)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->d3dMutex);
    if (!impl_->initialized || !impl_->videoSupportEnabled || !texture ||
        !IsSupportedFrameSize(width, height)) {
        error = L"D3D11映像フレームを表示できません。";
        return false;
    }

    Impl::Nv12ViewCacheEntry* entry = nullptr;
    for (auto& candidate : impl_->nv12ViewCache) {
        if (candidate.texture.Get() == texture && candidate.arraySlice == arraySlice) {
            entry = &candidate;
            break;
        }
    }

    D3D11_TEXTURE2D_DESC textureDesc{};
    if (entry) textureDesc = entry->textureDesc;
    else texture->GetDesc(&textureDesc);
    if (textureDesc.Format != DXGI_FORMAT_NV12 ||
        arraySlice >= textureDesc.ArraySize ||
        textureDesc.Width < static_cast<UINT>(width) ||
        textureDesc.Height < static_cast<UINT>(height) ||
        (textureDesc.Width & 1) || (textureDesc.Height & 1) ||
        (textureDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) {
        error = L"D3D11映像テクスチャ形式が対応していません。";
        return false;
    }
    if (!entry) {
        entry = &impl_->nv12ViewCache[impl_->nextNv12CacheEntry];
        impl_->nextNv12CacheEntry =
            (impl_->nextNv12CacheEntry + 1) % impl_->nv12ViewCache.size();
        entry->yView.Reset();
        entry->uvView.Reset();
        entry->texture.Reset();
        entry->textureDesc = {};

        D3D11_SHADER_RESOURCE_VIEW_DESC yDesc{};
        yDesc.Format = DXGI_FORMAT_R8_UNORM;
        yDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        yDesc.Texture2DArray.MostDetailedMip = 0;
        yDesc.Texture2DArray.MipLevels = 1;
        yDesc.Texture2DArray.FirstArraySlice = arraySlice;
        yDesc.Texture2DArray.ArraySize = 1;
        HRESULT hr = impl_->device->CreateShaderResourceView(texture, &yDesc,
            entry->yView.GetAddressOf());
        if (FAILED(hr) || !entry->yView) {
            entry->texture.Reset();
            error = L"NV12映像のYプレーン表示用ビューを作成できません。";
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC uvDesc{};
        uvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
        uvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        uvDesc.Texture2DArray.MostDetailedMip = 0;
        uvDesc.Texture2DArray.MipLevels = 1;
        uvDesc.Texture2DArray.FirstArraySlice = arraySlice;
        uvDesc.Texture2DArray.ArraySize = 1;
        hr = impl_->device->CreateShaderResourceView(texture, &uvDesc,
            entry->uvView.GetAddressOf());
        if (FAILED(hr) || !entry->uvView) {
            entry->yView.Reset();
            entry->texture.Reset();
            error = L"NV12映像のUVプレーン表示用ビューを作成できません。";
            return false;
        }
        entry->texture = texture;
        entry->textureDesc = textureDesc;
        entry->arraySlice = arraySlice;
    }

    impl_->activeNv12YView = entry->yView;
    impl_->activeNv12UvView = entry->uvView;
    impl_->retainedNv12YView.Reset();
    impl_->retainedNv12UvView.Reset();
    impl_->retainedNv12Texture.Reset();
    impl_->nv12Frame = true;
    impl_->frameWidth = width;
    impl_->frameHeight = height;
    const float constants[4] = {
        fullRange ? 1.0f : 0.0f, bt709 ? 1.0f : 0.0f,
        static_cast<float>(width) / textureDesc.Width,
        static_cast<float>(height) / textureDesc.Height
    };
    impl_->UpdateColorConstants(constants);
    RenderLocked();
    return true;
}

void VideoRenderer::ClearFrame()
{
    std::lock_guard<std::recursive_mutex> lock(impl_->d3dMutex);
    impl_->frameWidth = 0;
    impl_->frameHeight = 0;
    RenderLocked();
}

void VideoRenderer::ReleaseFrameResources()
{
    std::lock_guard<std::recursive_mutex> lock(impl_->d3dMutex);
    if (!impl_->initialized) return;
    if (impl_->context) {
        ID3D11ShaderResourceView* nullResources[] = { nullptr, nullptr };
        impl_->context->PSSetShaderResources(0, 2, nullResources);
    }
    impl_->activeNv12YView.Reset();
    impl_->activeNv12UvView.Reset();
    impl_->retainedNv12YView.Reset();
    impl_->retainedNv12UvView.Reset();
    impl_->retainedNv12Texture.Reset();
    for (auto& entry : impl_->nv12ViewCache) {
        entry.yView.Reset();
        entry.uvView.Reset();
        entry.texture.Reset();
        entry.textureDesc = {};
        entry.arraySlice = 0;
    }
    impl_->frameWidth = 0;
    impl_->frameHeight = 0;
    RenderLocked();
}

void VideoRenderer::TrimD3D11ViewCache()
{
    std::lock_guard<std::recursive_mutex> lock(impl_->d3dMutex);

    Impl::Nv12ViewCacheEntry* activeEntry = nullptr;
    for (auto& entry : impl_->nv12ViewCache) {
        if (impl_->activeNv12YView && impl_->activeNv12UvView &&
            entry.yView.Get() == impl_->activeNv12YView.Get() &&
            entry.uvView.Get() == impl_->activeNv12UvView.Get()) {
            activeEntry = &entry;
            break;
        }
    }

    // D3D11VA decodes into one array texture containing many reference
    // surfaces. Keep only the displayed slice when playback ends, otherwise
    // holding one SRV would retain the entire decoder surface pool.
    if (activeEntry && activeEntry->texture) {
        D3D11_TEXTURE2D_DESC sourceDesc{};
        activeEntry->texture->GetDesc(&sourceDesc);
        if (sourceDesc.ArraySize > 1) {
            D3D11_TEXTURE2D_DESC retainedDesc = sourceDesc;
            retainedDesc.ArraySize = 1;
            retainedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            retainedDesc.MiscFlags = 0;
            retainedDesc.Usage = D3D11_USAGE_DEFAULT;
            retainedDesc.CPUAccessFlags = 0;

            ComPtr<ID3D11Texture2D> retainedTexture;
            ComPtr<ID3D11ShaderResourceView> retainedYView;
            ComPtr<ID3D11ShaderResourceView> retainedUvView;
            HRESULT hr = impl_->device->CreateTexture2D(
                &retainedDesc, nullptr, retainedTexture.GetAddressOf());
            if (SUCCEEDED(hr) && retainedTexture) {
                const UINT sourceSubresource = D3D11CalcSubresource(
                    0, activeEntry->arraySlice, sourceDesc.MipLevels);
                impl_->context->CopySubresourceRegion(
                    retainedTexture.Get(), 0, 0, 0, 0,
                    activeEntry->texture.Get(), sourceSubresource, nullptr);

                D3D11_SHADER_RESOURCE_VIEW_DESC yDesc{};
                yDesc.Format = DXGI_FORMAT_R8_UNORM;
                yDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                yDesc.Texture2DArray.MostDetailedMip = 0;
                yDesc.Texture2DArray.MipLevels = 1;
                yDesc.Texture2DArray.FirstArraySlice = 0;
                yDesc.Texture2DArray.ArraySize = 1;
                hr = impl_->device->CreateShaderResourceView(
                    retainedTexture.Get(), &yDesc, retainedYView.GetAddressOf());

                D3D11_SHADER_RESOURCE_VIEW_DESC uvDesc{};
                uvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
                uvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                uvDesc.Texture2DArray.MostDetailedMip = 0;
                uvDesc.Texture2DArray.MipLevels = 1;
                uvDesc.Texture2DArray.FirstArraySlice = 0;
                uvDesc.Texture2DArray.ArraySize = 1;
                if (SUCCEEDED(hr) && retainedYView) {
                    hr = impl_->device->CreateShaderResourceView(
                        retainedTexture.Get(), &uvDesc, retainedUvView.GetAddressOf());
                }

                if (SUCCEEDED(hr) && retainedYView && retainedUvView) {
                    impl_->activeNv12YView = retainedYView;
                    impl_->activeNv12UvView = retainedUvView;
                    impl_->retainedNv12Texture = retainedTexture;
                    impl_->retainedNv12YView = retainedYView;
                    impl_->retainedNv12UvView = retainedUvView;
                }
            }
        }
    }

    for (auto& entry : impl_->nv12ViewCache) {
        entry.yView.Reset();
        entry.uvView.Reset();
        entry.texture.Reset();
        entry.textureDesc = {};
        entry.arraySlice = 0;
    }
    impl_->nextNv12CacheEntry = 0;
}

void VideoRenderer::Resize()
{
    std::lock_guard<std::recursive_mutex> lock(impl_->d3dMutex);
    if (!impl_->initialized) return;
    impl_->ReleaseTarget();
    RECT rc{}; GetClientRect(impl_->window, &rc);
    const UINT width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    const UINT height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
    if (SUCCEEDED(impl_->swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)))
        impl_->CreateTarget();
    RenderLocked();
}

void VideoRenderer::Render()
{
    std::lock_guard<std::recursive_mutex> lock(impl_->d3dMutex);
    RenderLocked();
}

void VideoRenderer::RenderLocked()
{
    if (!impl_->initialized || !impl_->renderTarget) return;
    RECT rc{}; GetClientRect(impl_->window, &rc);
    const float width = static_cast<float>(std::max<LONG>(1, rc.right - rc.left));
    const float height = static_cast<float>(std::max<LONG>(1, rc.bottom - rc.top));
    const float clear[4] = { 0, 0, 0, 1 };
    impl_->context->OMSetRenderTargets(1, impl_->renderTarget.GetAddressOf(), nullptr);
    impl_->context->ClearRenderTargetView(impl_->renderTarget.Get(), clear);

    if (impl_->activeNv12YView && impl_->activeNv12UvView &&
        impl_->frameWidth > 0 && impl_->frameHeight > 0) {
        const float sourceAspect = static_cast<float>(impl_->frameWidth) / impl_->frameHeight;
        const float targetAspect = width / height;
        D3D11_VIEWPORT vp{};
        if (targetAspect > sourceAspect) {
            vp.Height = height; vp.Width = height * sourceAspect;
            vp.TopLeftX = (width - vp.Width) * 0.5f;
        } else {
            vp.Width = width; vp.Height = width / sourceAspect;
            vp.TopLeftY = (height - vp.Height) * 0.5f;
        }
        vp.MinDepth = 0; vp.MaxDepth = 1;
        impl_->context->RSSetViewports(1, &vp);
        impl_->context->IASetInputLayout(nullptr);
        impl_->context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        impl_->context->VSSetShader(impl_->vertexShader.Get(), nullptr, 0);
        impl_->context->PSSetShader(impl_->pixelShader.Get(), nullptr, 0);
        ID3D11ShaderResourceView* resources[] = {
            impl_->activeNv12YView.Get(), impl_->activeNv12UvView.Get()
        };
        impl_->context->PSSetShaderResources(0, 2, resources);
        impl_->context->PSSetSamplers(0, 1, impl_->sampler.GetAddressOf());
        impl_->context->PSSetConstantBuffers(0, 1, impl_->colorBuffer.GetAddressOf());
        impl_->context->Draw(3, 0);
        ID3D11ShaderResourceView* nullResources[] = { nullptr, nullptr };
        impl_->context->PSSetShaderResources(0, 2, nullResources);
    }
    impl_->swapChain->Present(1, 0);
}
ID3D11Device* VideoRenderer::D3D11Device() const noexcept
{
    return impl_->device.Get();
}

bool VideoRenderer::D3D11VideoSupportEnabled() const noexcept
{
    return impl_->initialized && impl_->videoSupportEnabled;
}

std::recursive_mutex& VideoRenderer::D3D11Mutex() noexcept
{
    return impl_->d3dMutex;
}
