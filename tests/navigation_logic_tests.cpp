#include "navigation_logic.h"

#include <cstdlib>
#include <iostream>

namespace
{
    void Check(bool condition, const char* name)
    {
        if (!condition) {
            std::cerr << "FAILED: " << name << '\n';
            std::exit(1);
        }
    }
}

int main()
{
    constexpr std::int64_t current = 1000000;

    // Strict comparisons prevent pressing a direction from selecting the
    // currently displayed frame again.
    Check(IsNavigationFrameCandidate(NavigationKind::PreviousFrame,
        999999, current, false), "previous frame before current");
    Check(!IsNavigationFrameCandidate(NavigationKind::PreviousFrame,
        current, current, false), "previous frame excludes equality");
    Check(!IsNavigationFrameCandidate(NavigationKind::NextFrame,
        current, current, false), "next frame excludes equality");
    Check(IsNavigationFrameCandidate(NavigationKind::NextFrame,
        1000001, current, false), "next frame after current");

    // Keyframe navigation is deliberately separate from safe-cut IDR checks:
    // it follows the decoder's frame keyframe indication.
    Check(!IsNavigationFrameCandidate(NavigationKind::PreviousKeyframe,
        900000, current, false), "previous keyframe rejects non-keyframe");
    Check(IsNavigationFrameCandidate(NavigationKind::PreviousKeyframe,
        900000, current, true), "previous keyframe accepts keyframe");
    Check(!IsNavigationFrameCandidate(NavigationKind::NextKeyframe,
        1100000, current, false), "next keyframe rejects non-keyframe");
    Check(IsNavigationFrameCandidate(NavigationKind::NextKeyframe,
        1100000, current, true), "next keyframe accepts keyframe");

    // B-frame presentation timestamps may differ from packet/decode order;
    // selection is made using the decoded presentation timestamp.
    const std::int64_t presentationOrder[] = { 800000, 900000, 1000000, 1100000 };
    Check(IsNavigationFrameCandidate(NavigationKind::NextFrame,
        presentationOrder[3], current, false), "B-frame presentation-order successor");
    Check(IsNavigationScanPastTarget(NavigationKind::PreviousFrame,
        presentationOrder[2], current), "previous scan stops at current timestamp");
    Check(!IsNavigationScanPastTarget(NavigationKind::NextFrame,
        presentationOrder[3], current), "next scan continues until candidate");
    Check(IsNavigationFrameCandidate(NavigationKind::LastFrame,
        presentationOrder[3], current, false), "last frame remains eligible");

    std::cout << "Navigation selection tests passed\n";
    return 0;
}
