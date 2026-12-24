#include "nal_inspector.h"

namespace
{
    bool IsVcl(NalCodec codec, unsigned int type)
    {
        return codec == NalCodec::H264 ? (type >= 1 && type <= 5) : type <= 31;
    }

    bool IsApprovedIdr(NalCodec codec, unsigned int type)
    {
        return codec == NalCodec::H264 ? type == 5 : (type == 19 || type == 20);
    }
}

NalInspection InspectLengthPrefixedNals(
    NalCodec codec,
    const std::uint8_t* data,
    std::size_t size,
    unsigned int lengthFieldBytes)
{
    NalInspection result;
    if (!data || size == 0 || lengthFieldBytes < 1 || lengthFieldBytes > 4)
    {
        result.error = "Invalid input or NAL length-field size.";
        return result;
    }

    std::size_t offset = 0;
    bool sawVcl = false;
    bool allApproved = true;
    while (offset < size)
    {
        if (size - offset < lengthFieldBytes)
        {
            result.error = "Truncated NAL length field.";
            return result;
        }

        std::uint32_t nalSize = 0;
        for (unsigned int i = 0; i < lengthFieldBytes; ++i)
            nalSize = (nalSize << 8) | data[offset++];
        if (nalSize == 0 || static_cast<std::size_t>(nalSize) > size - offset)
        {
            result.error = "Zero-length or truncated NAL unit.";
            return result;
        }

        const std::uint8_t first = data[offset];
        if ((first & 0x80u) != 0)
        {
            result.error = "NAL forbidden_zero_bit is set.";
            return result;
        }

        unsigned int type = 0;
        if (codec == NalCodec::H264)
        {
            type = first & 0x1fu;
            if (type == 0 || type >= 24)
            {
                result.error = "Unsupported or invalid H.264 NAL unit type.";
                return result;
            }
            if (type == 5 && (first & 0x60u) == 0)
            {
                result.error = "H.264 IDR NAL has nal_ref_idc equal to zero.";
                return result;
            }
        }
        else
        {
            if (nalSize < 2)
            {
                result.error = "HEVC NAL unit header is truncated.";
                return result;
            }
            type = (first >> 1) & 0x3fu;
            if (((first & 0x01u) != 0) || ((data[offset + 1] & 0xf8u) != 0))
            {
                result.error = "HEVC multilayer NAL units are not supported.";
                return result;
            }
            if ((data[offset + 1] & 0x07u) == 0)
            {
                result.error = "HEVC temporal_id_plus1 is zero.";
                return result;
            }
        }

        if (IsVcl(codec, type))
        {
            sawVcl = true;
            ++result.vclNalCount;
            if (!IsApprovedIdr(codec, type))
                allApproved = false;
        }

        offset += static_cast<std::size_t>(nalSize);
    }

    result.valid = true;
    result.hasVcl = sawVcl;
    result.allVclAreApprovedIdr = sawVcl && allApproved;
    return result;
}
