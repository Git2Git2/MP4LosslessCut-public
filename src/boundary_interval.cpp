#include "boundary_interval.h"

extern "C" {
#include <libavutil/mathematics.h>
}

bool IsValidBoundaryInterval(
    const BoundaryPoint& start,
    const BoundaryPoint& end)
{
    if (!start.valid || !end.valid ||
        start.timeBase.num <= 0 || start.timeBase.den <= 0 ||
        end.timeBase.num <= 0 || end.timeBase.den <= 0)
        return false;

    return av_compare_ts(start.pts, start.timeBase, end.pts, end.timeBase) < 0;
}
