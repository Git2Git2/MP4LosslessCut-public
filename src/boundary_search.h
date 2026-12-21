#pragma once

#include <atomic>
#include <cstdint>
#include <string>

extern "C" {
#include <libavutil/rational.h>
}

enum class BoundarySearchDirection
{
    AtOrAfter,
    AtOrBefore
};

struct BoundaryPoint
{
    bool valid = false;
    std::int64_t pts = 0;
    AVRational timeBase{ 0, 1 };
    double seconds = 0.0;
};

struct BoundarySearchResult
{
    bool success = false;
    BoundaryPoint point;
    std::wstring error;
};

BoundarySearchResult FindSafeBoundary(
    const std::wstring& path,
    double requestedSeconds,
    BoundarySearchDirection direction,
    const std::atomic_bool& cancelled);

bool IsValidBoundaryInterval(
    const BoundaryPoint& start,
    const BoundaryPoint& end);
