#pragma once

#include <cstdint>

enum class NavigationKind
{
    PreviousFrame,
    NextFrame,
    PreviousKeyframe,
    NextKeyframe,
    LastFrame
};

inline bool IsNavigationFrameCandidate(
    NavigationKind kind, std::int64_t frameUs,
    std::int64_t targetUs, bool keyframe)
{
    switch (kind) {
    case NavigationKind::PreviousFrame:
        return frameUs < targetUs;
    case NavigationKind::NextFrame:
        return frameUs > targetUs;
    case NavigationKind::PreviousKeyframe:
        return frameUs < targetUs && keyframe;
    case NavigationKind::NextKeyframe:
        return frameUs > targetUs && keyframe;
    case NavigationKind::LastFrame:
        return true;
    }
    return false;
}

inline bool IsNavigationScanPastTarget(
    NavigationKind kind, std::int64_t frameUs, std::int64_t targetUs)
{
    return (kind == NavigationKind::PreviousFrame ||
        kind == NavigationKind::PreviousKeyframe) && frameUs >= targetUs;
}
