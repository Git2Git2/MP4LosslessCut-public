#pragma once

#include <cstdint>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

// Shared owner for the input-side FFmpeg session used by navigation and
// seek preview. Decoder policy and frame selection remain caller-specific.
class DecoderSession
{
public:
    DecoderSession() = default;
    ~DecoderSession();
    DecoderSession(const DecoderSession&) = delete;
    DecoderSession& operator=(const DecoderSession&) = delete;

    int Open(const std::wstring& path, AVIOInterruptCB interrupt);
    int FindStreamInfo();
    int PrepareDecoder(AVStream* stream, const AVCodec* decoder);
    int OpenDecoder();
    int SeekFrame(int streamIndex, std::int64_t timestamp, int flags);
    void FlushDecoderBuffers() noexcept;
    AVFormatContext* Get() const noexcept { return format_; }
    AVCodecContext* GetDecoder() const noexcept { return codec_; }

private:
    AVFormatContext* format_ = nullptr;
    const AVCodec* decoder_ = nullptr;
    AVCodecContext* codec_ = nullptr;
};
