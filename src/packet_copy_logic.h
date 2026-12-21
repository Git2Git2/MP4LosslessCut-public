#pragma once

#include <cstdint>
#include <limits>

enum class PacketCopyDecision
{
    Skip,
    Copy,
    EndBoundary,
    Invalid
};

struct PacketCopySelection
{
    PacketCopyDecision decision = PacketCopyDecision::Invalid;
    std::int64_t duration = 0;
    std::int64_t leadingTrim = 0;
    std::int64_t trailingTrim = 0;
};

// All timestamps must already be rescaled to the same integer time base.
// Video packets are inspected in demux/decode order; B is an exclusive,
// previously verified IDR boundary and must be encountered explicitly.
inline PacketCopySelection SelectVideoPacket(
    std::int64_t pts,
    bool hasPts,
    std::int64_t start,
    std::int64_t end)
{
    if (!hasPts || start >= end)
        return {};

    if (pts == end)
        return { PacketCopyDecision::EndBoundary, 0, 0, 0 };

    if (pts < start)
        return { PacketCopyDecision::Skip, 0, 0, 0 };

    if (pts > end)
        return {};

    return { PacketCopyDecision::Copy, 0, 0, 0 };
}

// Audio packets are selected by their presentation interval. The caller
// retains a negative relative PTS for a packet overlapping A and shortens
// duration when the final packet crosses B. The MP4 muxer/edit-list behavior
// must still be validated against real files before this policy is accepted.
inline PacketCopySelection SelectAudioPacket(
    std::int64_t pts,
    bool hasPts,
    std::int64_t duration,
    std::int64_t start,
    std::int64_t end)
{
    if (!hasPts || duration <= 0 || start >= end ||
        pts > std::numeric_limits<std::int64_t>::max() - duration)
        return {};

    const std::int64_t packetEnd = pts + duration;
    if (packetEnd <= start || pts >= end)
        return { PacketCopyDecision::Skip, 0, 0, 0 };

    const std::int64_t leadingTrim = pts < start ? start - pts : 0;
    const std::int64_t trailingTrim = packetEnd > end ? packetEnd - end : 0;
    const std::int64_t selectedDuration = duration - trailingTrim;
    if (selectedDuration <= 0 || leadingTrim >= duration)
        return {};

    return {
        PacketCopyDecision::Copy,
        selectedDuration,
        leadingTrim,
        trailingTrim
    };
}
