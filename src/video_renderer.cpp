#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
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
    // Keep the SEH boundary in a small function with no C++ objects that
    // require stack unwinding. This lets diagnostics identify a fault inside
    // the D3D11 call instead of terminating the entire application.
    DWORD TryUpdateSubresource(
        ID3D11DeviceContext* context,
        ID3D11Resource* resource,
        const void* data,
        UINT rowPitch,
        UINT depthPitch)
    {
        __try {
            context->UpdateSubresource(resource, 0, nullptr, data, rowPitch, depthPitch);
            return ERROR_SUCCESS;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return GetExceptionCode();
        }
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
Texture2D texY : register(t0);
Texture2D texU : register(t1);
Texture2D texV : register(t2);
SamplerState sampleLinear : register(s0);
cbuffer ColorInfo : register(b0) { float4 flags; };
float4 main(float4 position : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET
{
    float y = texY.Sample(sampleLinear, uv).r;
    float u = texU.Sample(sampleLinear, uv).r - 0.5;
    float v = texV.Sample(sampleLinear, uv).r - 0.5;
    if (flags.x < 0.5) {
        y = (y - 16.0 / 255.0) * (255.0 / 219.0);
        u *= 255.0 / 224.0;
        v *= 255.0 / 224.0;
    }
    float3 rgb;
    if (flags.y > 0.5) {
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
    ComPtr<ID3D11Texture2D> yTexture, uTexture, vTexture;
    ComPtr<ID3D11ShaderResourceView> yView, uView, vView;
    int frameWidth = 0;
    int frameHeight = 0;
    bool initialized = false;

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
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        &sd, &impl_->swapChain, &impl_->device, &obtained, &impl_->context);
    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &sd, &impl_->swapChain, &impl_->device, &obtained, &impl_->context);
    }
    if (FAILED(hr)) {
        error = L"D3D11デバイスを初期化できません。";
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
    impl_->initialized = true;
    Render();
    return true;
}

bool VideoRenderer::SetFrame(const VideoFrame& frame, std::wstring& error)
{
    RendererDiagnostic(L"SetFrame entered");
    if (!impl_->initialized || frame.width <= 0 || frame.height <= 0 ||
        frame.y.size() != static_cast<size_t>(frame.width) * frame.height ||
        frame.u.size() != static_cast<size_t>((frame.width + 1) / 2) * ((frame.height + 1) / 2) ||
        frame.v.size() != frame.u.size()) {
        error = L"映像フレームのデータが不正です。";
        return false;
    }

    RendererDiagnostic(L"frame validation passed");
    const UINT cw = static_cast<UINT>((frame.width + 1) / 2);
    const UINT ch = static_cast<UINT>((frame.height + 1) / 2);
    const UINT dims[3][2] = {
        {static_cast<UINT>(frame.width), static_cast<UINT>(frame.height)},
        {cw, ch}, {cw, ch}
    };

    if (impl_->frameWidth != frame.width || impl_->frameHeight != frame.height ||
        !impl_->yTexture || !impl_->uTexture || !impl_->vTexture) {
        impl_->yView.Reset(); impl_->uView.Reset(); impl_->vView.Reset();
        impl_->yTexture.Reset(); impl_->uTexture.Reset(); impl_->vTexture.Reset();
        // Select renderer-owned COM members directly; avoid arrays of
        // ComPtr pointers while diagnosing unexpected reference loss.
        RendererDiagnostic(L"creating plane textures");
        for (int i = 0; i < 3; ++i) {
            RendererDiagnostic(i == 0 ? L"creating Y texture" : (i == 1 ? L"creating U texture" : L"creating V texture"));
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = dims[i][0]; desc.Height = dims[i][1];
            desc.MipLevels = 1; desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = 0;
            // Create into local ComPtr instances first. This avoids leaving a member
            // ComPtr partially initialized if the driver/API reports success without
            // returning a usable interface, and lets us validate each returned pointer.
            ComPtr<ID3D11Texture2D> createdTexture;
            const HRESULT textureHr = impl_->device->CreateTexture2D(
                &desc, nullptr, createdTexture.GetAddressOf());
            wchar_t createDetail[256]{};
            swprintf_s(createDetail, _countof(createDetail),
                L"CREATE %s texture: hr=0x%08lX result=%p",
                i == 0 ? L"Y" : (i == 1 ? L"U" : L"V"),
                static_cast<unsigned long>(textureHr), createdTexture.Get());
            RendererDiagnostic(createDetail);
            if (FAILED(textureHr) || !createdTexture) {
                error = L"D3D11映像テクスチャを作成できません。";
                return false;
            }

            ComPtr<ID3D11ShaderResourceView> createdView;
            const HRESULT viewHr = impl_->device->CreateShaderResourceView(
                createdTexture.Get(), nullptr, createdView.GetAddressOf());
            swprintf_s(createDetail, _countof(createDetail),
                L"CREATE %s view: hr=0x%08lX result=%p",
                i == 0 ? L"Y" : (i == 1 ? L"U" : L"V"),
                static_cast<unsigned long>(viewHr), createdView.Get());
            RendererDiagnostic(createDetail);
            if (FAILED(viewHr) || !createdView) {
                error = L"D3D11映像テクスチャ表示用ビューを作成できません。";
                return false;
            }

            // Copy the COM references into the renderer-owned members. WRL's
            // copy assignment performs AddRef and avoids ownership-transfer ambiguity.
            ComPtr<ID3D11Texture2D>& textureSlot =
                (i == 0) ? impl_->yTexture : (i == 1) ? impl_->uTexture : impl_->vTexture;
            ComPtr<ID3D11ShaderResourceView>& viewSlot =
                (i == 0) ? impl_->yView : (i == 1) ? impl_->uView : impl_->vView;
            textureSlot = createdTexture;
            viewSlot = createdView;
            swprintf_s(createDetail, _countof(createDetail),
                L"STORE %s: texture=%p view=%p",
                i == 0 ? L"Y" : (i == 1 ? L"U" : L"V"),
                textureSlot.Get(), viewSlot.Get());
            RendererDiagnostic(createDetail);
            if (!textureSlot.Get() || !viewSlot.Get()) {
                RendererDiagnostic(L"ERROR: D3D11 member ComPtr remained null after copy assignment");
                error = L"D3D11映像テクスチャを保持できません。";
                return false;
            }
        }
        RendererDiagnostic(L"all plane textures created");
        wchar_t memberState[512]{};
        swprintf_s(memberState, _countof(memberState),
            L"MEMBERS before dimensions: impl=%p yMember=%p y=%p uMember=%p u=%p vMember=%p v=%p",
            impl_.get(), &impl_->yTexture, impl_->yTexture.Get(),
            &impl_->uTexture, impl_->uTexture.Get(),
            &impl_->vTexture, impl_->vTexture.Get());
        RendererDiagnostic(memberState);
        impl_->frameWidth = frame.width;
        impl_->frameHeight = frame.height;
        swprintf_s(memberState, _countof(memberState),
            L"MEMBERS after dimensions: impl=%p yMember=%p y=%p uMember=%p u=%p vMember=%p v=%p",
            impl_.get(), &impl_->yTexture, impl_->yTexture.Get(),
            &impl_->uTexture, impl_->uTexture.Get(),
            &impl_->vTexture, impl_->vTexture.Get());
        RendererDiagnostic(memberState);
    }

    wchar_t memberState[512]{};
    swprintf_s(memberState, _countof(memberState),
        L"TRACE A before plane arrays: impl=%p y=%p u=%p v=%p",
        impl_.get(), impl_->yTexture.Get(), impl_->uTexture.Get(), impl_->vTexture.Get());
    RendererDiagnostic(memberState);
    const std::vector<uint8_t>* planes[3] = { &frame.y, &frame.u, &frame.v };
    swprintf_s(memberState, _countof(memberState),
        L"TRACE B after plane array: impl=%p y=%p u=%p v=%p",
        impl_.get(), impl_->yTexture.Get(), impl_->uTexture.Get(), impl_->vTexture.Get());
    RendererDiagnostic(memberState);
    // Resolve the texture directly in the upload loop; no pointer array.
    swprintf_s(memberState, _countof(memberState),
        L"TRACE C after texture array: impl=%p y=%p u=%p v=%p",
        impl_.get(), impl_->yTexture.Get(), impl_->uTexture.Get(), impl_->vTexture.Get());
    RendererDiagnostic(memberState);
    RendererDiagnostic(L"starting plane uploads with guarded UpdateSubresource");
    swprintf_s(memberState, _countof(memberState),
        L"TRACE D after upload-start log: impl=%p y=%p u=%p v=%p",
        impl_.get(), impl_->yTexture.Get(), impl_->uTexture.Get(), impl_->vTexture.Get());
    RendererDiagnostic(memberState);
    swprintf_s(memberState, _countof(memberState),
        L"TRACE E final: impl=%p yMember=%p y=%p uMember=%p u=%p vMember=%p v=%p",
        impl_.get(), &impl_->yTexture, impl_->yTexture.Get(),
        &impl_->uTexture, impl_->uTexture.Get(),
        &impl_->vTexture, impl_->vTexture.Get());
    RendererDiagnostic(memberState);
    if (!impl_->context || !impl_->device) {
        RendererDiagnostic(L"ERROR: D3D11 context or device is null");
        error = L"D3D11描画コンテキストが利用できません。";
        return false;
    }
    for (int i = 0; i < 3; ++i) {
        const wchar_t* planeName = i == 0 ? L"Y" : (i == 1 ? L"U" : L"V");
        ID3D11Texture2D* texture =
            (i == 0) ? impl_->yTexture.Get() :
            (i == 1) ? impl_->uTexture.Get() : impl_->vTexture.Get();
        const bool textureValid = texture != nullptr;
        const bool planeSlotValid = planes[i] != nullptr;
        const size_t planeSize = planeSlotValid ? planes[i]->size() : 0;
        const bool planeDataValid = planeSlotValid && planeSize != 0;
        wchar_t validation[512]{};
        swprintf_s(validation, _countof(validation),
            L"VALIDATE %s: texture=%u planeSlot=%u planeSize=%zu frameY=%zu frameU=%zu frameV=%zu",
            planeName, textureValid ? 1u : 0u, planeSlotValid ? 1u : 0u, planeSize,
            frame.y.size(), frame.u.size(), frame.v.size());
        RendererDiagnostic(validation);
        if (!textureValid || !planeSlotValid || !planeDataValid) {
            RendererDiagnostic(L"ERROR: detailed texture/plane validation failed");
            error = L"D3D11テクスチャまたは映像プレーンの状態が不正です。詳細は診断ログを確認してください。";
            return false;
        }
        const UINT rowBytes = dims[i][0];
        const size_t expectedBytes = static_cast<size_t>(rowBytes) * dims[i][1];
        if (planes[i]->size() != expectedBytes) {
            RendererDiagnostic(L"ERROR: source plane size does not match texture dimensions");
            error = L"映像データのサイズがテクスチャと一致しません。";
            return false;
        }
        wchar_t detail[512]{};
        swprintf_s(detail, _countof(detail),
            L"upload %s: context=%p device=%p texture=%p data=%p width=%u height=%u rowPitch=%u bytes=%zu",
            planeName, impl_->context.Get(), impl_->device.Get(), texture,
            planes[i]->data(), dims[i][0], dims[i][1], rowBytes, planes[i]->size());
        RendererDiagnostic(detail);

        const DWORD exceptionCode = TryUpdateSubresource(
            impl_->context.Get(), texture, planes[i]->data(), rowBytes, 0);
        if (exceptionCode != ERROR_SUCCESS) {
            swprintf_s(detail, _countof(detail),
                L"ERROR: UpdateSubresource raised SEH exception 0x%08lX on %s plane",
                exceptionCode, planeName);
            RendererDiagnostic(detail);
            error = L"D3D11への映像データ転送中に内部エラーが発生しました。";
            return false;
        }
        RendererDiagnostic(i == 0 ? L"Y update complete" : (i == 1 ? L"U update complete" : L"V update complete"));
    }

    RendererDiagnostic(L"updating color constants");
    float flags[4] = { frame.fullRange ? 1.0f : 0.0f, frame.bt709 ? 1.0f : 0.0f, 0, 0 };
    impl_->context->UpdateSubresource(impl_->colorBuffer.Get(), 0, nullptr, flags, 0, 0);
    RendererDiagnostic(L"calling Render");
    Render();
    RendererDiagnostic(L"Render returned");
    return true;
}

void VideoRenderer::Resize()
{
    if (!impl_->initialized) return;
    impl_->ReleaseTarget();
    RECT rc{}; GetClientRect(impl_->window, &rc);
    const UINT width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    const UINT height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
    if (SUCCEEDED(impl_->swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)))
        impl_->CreateTarget();
    Render();
}

void VideoRenderer::Render()
{
    if (!impl_->initialized || !impl_->renderTarget) return;
    RECT rc{}; GetClientRect(impl_->window, &rc);
    const float width = static_cast<float>(std::max<LONG>(1, rc.right - rc.left));
    const float height = static_cast<float>(std::max<LONG>(1, rc.bottom - rc.top));
    const float clear[4] = { 0, 0, 0, 1 };
    impl_->context->OMSetRenderTargets(1, impl_->renderTarget.GetAddressOf(), nullptr);
    impl_->context->ClearRenderTargetView(impl_->renderTarget.Get(), clear);

    if (impl_->yView && impl_->frameWidth > 0 && impl_->frameHeight > 0) {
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
        ID3D11ShaderResourceView* resources[] = { impl_->yView.Get(), impl_->uView.Get(), impl_->vView.Get() };
        impl_->context->PSSetShaderResources(0, 3, resources);
        impl_->context->PSSetSamplers(0, 1, impl_->sampler.GetAddressOf());
        impl_->context->PSSetConstantBuffers(0, 1, impl_->colorBuffer.GetAddressOf());
        impl_->context->Draw(3, 0);
        ID3D11ShaderResourceView* nullResources[] = { nullptr, nullptr, nullptr };
        impl_->context->PSSetShaderResources(0, 3, nullResources);
    }
    impl_->swapChain->Present(1, 0);
}
