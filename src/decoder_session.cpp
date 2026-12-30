#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "decoder_session.h"

extern "C" {
#include <libavutil/error.h>
}

#include <cerrno>
#include <cstddef>
#include <string>

DecoderSession::~DecoderSession()
{
    avcodec_free_context(&codec_);
    if (format_)
        avformat_close_input(&format_);
}

int DecoderSession::Open(const std::wstring& path, AVIOInterruptCB interrupt)
{
    avcodec_free_context(&codec_);
    decoder_ = nullptr;
    if (format_)
        avformat_close_input(&format_);

    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        path.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1)
        return AVERROR(EINVAL);

    std::string utf8(static_cast<std::size_t>(size), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        path.c_str(), -1, utf8.data(), size, nullptr, nullptr))
        return AVERROR(EINVAL);
    utf8.pop_back();

    format_ = avformat_alloc_context();
    if (!format_)
        return AVERROR(ENOMEM);

    format_->interrupt_callback = interrupt;
    const int result = avformat_open_input(&format_, utf8.c_str(), nullptr, nullptr);
    if (result < 0 && format_)
        avformat_close_input(&format_);
    return result;
}

int DecoderSession::FindStreamInfo()
{
    return format_ ? avformat_find_stream_info(format_, nullptr) : AVERROR(EINVAL);
}

int DecoderSession::PrepareDecoder(AVStream* stream, const AVCodec* decoder)
{
    avcodec_free_context(&codec_);
    decoder_ = nullptr;
    if (!stream || !stream->codecpar || !decoder)
        return AVERROR(EINVAL);

    codec_ = avcodec_alloc_context3(decoder);
    if (!codec_)
        return AVERROR(ENOMEM);

    const int result = avcodec_parameters_to_context(codec_, stream->codecpar);
    if (result < 0) {
        avcodec_free_context(&codec_);
        return result;
    }

    decoder_ = decoder;
    codec_->pkt_timebase = stream->time_base;
    return 0;
}

int DecoderSession::OpenDecoder()
{
    if (!codec_ || !decoder_)
        return AVERROR(EINVAL);
    return avcodec_open2(codec_, decoder_, nullptr);
}

int DecoderSession::SeekFrame(int streamIndex, std::int64_t timestamp, int flags)
{
    return format_ ? av_seek_frame(format_, streamIndex, timestamp, flags)
        : AVERROR(EINVAL);
}

void DecoderSession::FlushDecoderBuffers() noexcept
{
    if (codec_)
        avcodec_flush_buffers(codec_);
}
