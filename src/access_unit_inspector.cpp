#include "access_unit_inspector.h"

#include "nal_inspector.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/mem.h>
#include <libavutil/error.h>
}

#include <cerrno>
#include <cstdint>
#include <limits>

namespace
{
    struct CodecContextOwner
    {
        AVCodecContext* value = avcodec_alloc_context3(nullptr);
        ~CodecContextOwner() { avcodec_free_context(&value); }
    };

    struct ParserOwner
    {
        AVCodecParserContext* value = nullptr;
        ~ParserOwner() { if (value) av_parser_close(value); }
    };

    struct BitstreamFilterOwner
    {
        AVBSFContext* value = nullptr;
        ~BitstreamFilterOwner() { av_bsf_free(&value); }
    };

    struct PacketOwner
    {
        AVPacket* value = av_packet_alloc();
        ~PacketOwner() { av_packet_free(&value); }
    };

    bool GetNalLengthFieldBytes(
        const AVCodecParameters* parameters,
        unsigned int& lengthBytes,
        std::string& error)
    {
        if (!parameters || !parameters->extradata || parameters->extradata_size < 5 ||
            parameters->extradata[0] != 1)
        {
            error = "Missing or unsupported AVC/HEVC decoder configuration record.";
            return false;
        }

        if (parameters->codec_id == AV_CODEC_ID_H264)
        {
            if (parameters->extradata_size < 7)
            {
                error = "The AVC configuration record is truncated.";
                return false;
            }
            lengthBytes = (parameters->extradata[4] & 0x03u) + 1u;
        }
        else if (parameters->codec_id == AV_CODEC_ID_HEVC)
        {
            if (parameters->extradata_size < 23)
            {
                error = "The HEVC configuration record is truncated.";
                return false;
            }
            lengthBytes = (parameters->extradata[21] & 0x03u) + 1u;
        }
        else
        {
            error = "Only H.264 and HEVC video packets are supported.";
            return false;
        }

        return true;
    }

    bool FeedParser(
        AVCodecParserContext* parser,
        AVCodecContext* codec,
        const AVPacket* packet,
        std::size_t& count,
        std::size_t& outputBytes,
        std::string& error)
    {
        const std::uint8_t* input = packet->data;
        int remaining = packet->size;
        unsigned int noProgressCount = 0;

        while (remaining > 0)
        {
            std::uint8_t* parsedData = nullptr;
            int parsedSize = 0;
            const int consumed = av_parser_parse2(
                parser, codec, &parsedData, &parsedSize,
                input, remaining, packet->pts, packet->dts, packet->pos);

            if (consumed < 0 || consumed > remaining || parsedSize < 0)
            {
                error = "FFmpeg could not parse the converted access-unit data.";
                return false;
            }

            if (parsedSize > 0)
            {
                if (static_cast<std::size_t>(parsedSize) >
                    std::numeric_limits<std::size_t>::max() - outputBytes)
                {
                    error = "The parser returned an invalid access-unit size.";
                    return false;
                }
                ++count;
                outputBytes += static_cast<std::size_t>(parsedSize);
            }

            if (consumed == 0)
            {
                if (parsedSize == 0 || ++noProgressCount > 8)
                {
                    error = "The parser made no progress while inspecting the sample.";
                    return false;
                }
            }
            else
            {
                noProgressCount = 0;
                input += consumed;
                remaining -= consumed;
            }
        }

        return true;
    }

    bool CountParsedAccessUnits(
        AVCodecParserContext* parser,
        AVCodecContext* codec,
        AVBSFContext* filter,
        const AVPacket* sourcePacket,
        std::size_t& count,
        std::size_t& convertedBytes,
        std::size_t& parsedBytes,
        std::string& error)
    {
        PacketOwner input;
        PacketOwner output;
        if (!input.value || !output.value)
        {
            error = "Could not allocate a packet for access-unit inspection.";
            return false;
        }

        if (av_packet_ref(input.value, sourcePacket) < 0)
        {
            error = "Could not reference the source video sample.";
            return false;
        }

        int result = av_bsf_send_packet(filter, input.value);
        if (result < 0)
        {
            error = "FFmpeg could not convert the MP4 sample to Annex B.";
            return false;
        }

        std::size_t convertedPacketCount = 0;
        while ((result = av_bsf_receive_packet(filter, output.value)) >= 0)
        {
            if (!output.value->data || output.value->size <= 0 ||
                static_cast<std::size_t>(output.value->size) >
                    std::numeric_limits<std::size_t>::max() - convertedBytes)
            {
                error = "The MP4-to-Annex-B filter returned an invalid packet.";
                return false;
            }

            ++convertedPacketCount;
            convertedBytes += static_cast<std::size_t>(output.value->size);
            if (!FeedParser(parser, codec, output.value, count, parsedBytes, error))
                return false;
            av_packet_unref(output.value);
        }

        if (result != AVERROR(EAGAIN) && result != AVERROR_EOF)
        {
            error = "FFmpeg could not finish converting the MP4 sample.";
            return false;
        }

        if (convertedPacketCount == 0)
        {
            error = "The MP4-to-Annex-B filter produced no video packet.";
            return false;
        }

        std::uint8_t* parsedData = nullptr;
        int parsedSize = 0;
        const int flushResult = av_parser_parse2(
            parser, codec, &parsedData, &parsedSize,
            nullptr, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, -1);

        if (flushResult < 0 || parsedSize < 0)
        {
            error = "FFmpeg could not finish parsing the sample.";
            return false;
        }

        if (parsedSize > 0)
        {
            ++count;
            parsedBytes += static_cast<std::size_t>(parsedSize);
        }

        return true;
    }
}

AccessUnitInspection InspectMp4VideoPacket(
    const AVCodecParameters* codecParameters,
    const AVPacket* packet)
{
    AccessUnitInspection result;
    if (!codecParameters || !packet || !packet->data || packet->size <= 0)
    {
        result.error = "The video sample is empty or invalid.";
        return result;
    }

    unsigned int lengthBytes = 0;
    if (!GetNalLengthFieldBytes(codecParameters, lengthBytes, result.error))
        return result;

    const NalCodec nalCodec = codecParameters->codec_id == AV_CODEC_ID_H264
        ? NalCodec::H264 : NalCodec::Hevc;
    const NalInspection nal = InspectLengthPrefixedNals(
        nalCodec, packet->data, static_cast<std::size_t>(packet->size), lengthBytes);

    if (!nal.valid)
    {
        result.error = nal.error;
        return result;
    }

    if (!nal.hasVcl)
    {
        result.error = "The sample contains no coded video slices.";
        return result;
    }

    if (!nal.allVclAreApprovedIdr)
    {
        result.error = "The sample does not contain only approved IDR slices.";
        return result;
    }

    const char* filterName = codecParameters->codec_id == AV_CODEC_ID_H264
        ? "h264_mp4toannexb" : "hevc_mp4toannexb";
    const AVBitStreamFilter* filterDefinition = av_bsf_get_by_name(filterName);
    if (!filterDefinition)
    {
        result.error = "The required FFmpeg MP4-to-Annex-B filter is unavailable.";
        return result;
    }

    BitstreamFilterOwner filter;
    if (av_bsf_alloc(filterDefinition, &filter.value) < 0 || !filter.value)
    {
        result.error = "Could not allocate the FFmpeg MP4-to-Annex-B filter.";
        return result;
    }

    if (avcodec_parameters_copy(filter.value->par_in, codecParameters) < 0 ||
        av_bsf_init(filter.value) < 0)
    {
        result.error = "The MP4 decoder configuration could not be converted safely.";
        return result;
    }

    CodecContextOwner codec;
    if (!codec.value ||
        avcodec_parameters_to_context(codec.value, filter.value->par_out) < 0)
    {
        result.error = "Could not initialize the Annex-B parser context.";
        return result;
    }

    ParserOwner parser;
    parser.value = av_parser_init(codecParameters->codec_id);
    if (!parser.value)
    {
        result.error = "The required FFmpeg access-unit parser is unavailable.";
        return result;
    }

    std::size_t convertedBytes = 0;
    std::size_t parsedBytes = 0;
    if (!CountParsedAccessUnits(parser.value, codec.value, filter.value, packet,
            result.parsedAccessUnitCount, convertedBytes, parsedBytes, result.error))
        return result;

    if (result.parsedAccessUnitCount != 1 || parsedBytes != convertedBytes)
    {
        result.error = "The sample does not parse as exactly one complete access unit.";
        return result;
    }

    result.valid = true;
    result.singleAccessUnit = true;
    result.approvedIdr = nal.allVclAreApprovedIdr && parser.value->key_frame == 1;
    if (!nal.allVclAreApprovedIdr)
        result.error = "The access unit is not an approved H.264/HEVC IDR boundary.";
    else if (parser.value->key_frame != 1)
        result.error = "FFmpeg did not confirm a complete IDR picture.";

    return result;
}
