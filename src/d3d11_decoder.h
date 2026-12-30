#pragma once

#include "d3d11_device.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
}

struct SharedD3D11DecoderState
{
    AVPixelFormat pixelFormat = AV_PIX_FMT_NONE;
    bool enabled = false;
};

inline AVPixelFormat SelectSharedD3D11Format(
    AVCodecContext* context, const AVPixelFormat* formats)
{
    const auto* state = context
        ? static_cast<const SharedD3D11DecoderState*>(context->opaque) : nullptr;
    if (!formats) return AV_PIX_FMT_NONE;
    if (state && state->enabled) {
        for (const AVPixelFormat* format = formats;
            *format != AV_PIX_FMT_NONE; ++format) {
            if (*format == state->pixelFormat)
                return *format;
        }
    }
    for (const AVPixelFormat* format = formats;
        *format != AV_PIX_FMT_NONE; ++format) {
        const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(*format);
        if (descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL))
            return *format;
    }
    return AV_PIX_FMT_NONE;
}

inline bool ConfigureSharedD3D11Decoder(
    AVCodecContext* codec, const AVCodec* decoder, VideoRenderer* renderer,
    SharedD3D11DecoderState* state)
{
    if (!codec || !decoder || !renderer || !state ||
        (codec->codec_id != AV_CODEC_ID_H264 &&
            codec->codec_id != AV_CODEC_ID_HEVC))
        return false;

    state->pixelFormat = AV_PIX_FMT_NONE;
    state->enabled = false;
    for (int index = 0;; ++index) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(decoder, index);
        if (!config) break;
        if (config->pix_fmt != AV_PIX_FMT_D3D11 ||
            config->device_type != AV_HWDEVICE_TYPE_D3D11VA ||
            !(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
            continue;

        AVBufferRef* device = CreateSharedD3D11Device(renderer);
        if (!device) return false;
        AVBufferRef* deviceReference = av_buffer_ref(device);
        av_buffer_unref(&device);
        if (!deviceReference) return false;

        state->pixelFormat = config->pix_fmt;
        state->enabled = true;
        codec->opaque = state;
        codec->get_format = SelectSharedD3D11Format;
        codec->hw_device_ctx = deviceReference;
        return true;
    }
    return false;
}
