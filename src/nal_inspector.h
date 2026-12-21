#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

enum class NalCodec
{
    H264,
    Hevc
};

struct NalInspection
{
    bool valid = false;
    bool hasVcl = false;
    bool allVclAreApprovedIdr = false;
    std::size_t vclNalCount = 0;
    std::string error;
};

// Inspects length-prefixed MP4 sample NAL units. This classifies NAL types only;
// it does not prove that the sample contains exactly one access unit.
NalInspection InspectLengthPrefixedNals(
    NalCodec codec,
    const std::uint8_t* data,
    std::size_t size,
    unsigned int lengthFieldBytes);
