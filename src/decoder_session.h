#pragma once

#include <string>

extern "C" {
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
    AVFormatContext* Get() const noexcept { return format_; }

private:
    AVFormatContext* format_ = nullptr;
};
