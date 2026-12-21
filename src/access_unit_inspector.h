#pragma once

#include <cstddef>
#include <string>

extern "C" {
#include <libavcodec/codec_par.h>
#include <libavcodec/packet.h>
}

struct AccessUnitInspection
{
    bool valid = false;
    bool singleAccessUnit = false;
    bool approvedIdr = false;
    std::size_t parsedAccessUnitCount = 0;
    std::string error;
};

// Validates the MP4 length-prefixed NAL layout and asks FFmpeg's codec parser
// to verify that the demuxed sample contains exactly one access unit.
AccessUnitInspection InspectMp4VideoPacket(
    const AVCodecParameters* codecParameters,
    const AVPacket* packet);
