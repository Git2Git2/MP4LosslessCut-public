#pragma once

#include <cstdint>

extern "C" {
#include <libavutil/rational.h>
}

struct BoundaryPoint
{
    bool valid = false;
    std::int64_t pts = 0;
    AVRational timeBase{ 0, 1 };
    double seconds = 0.0;
};

bool IsValidBoundaryInterval(
    const BoundaryPoint& start,
    const BoundaryPoint& end);
