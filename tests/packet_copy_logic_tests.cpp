#include "packet_copy_logic.h"

#include <cstdlib>
#include <iostream>

namespace
{
    int failures = 0;

    void Check(bool condition, const char* name)
    {
        if (!condition)
        {
            std::cerr << "FAILED: " << name << '\n';
            ++failures;
        }
    }
}

int main()
{
    {
        const auto before = SelectVideoPacket(99, true, 100, 200);
        Check(before.decision == PacketCopyDecision::Skip,
            "video before A is skipped");

        const auto atStart = SelectVideoPacket(100, true, 100, 200);
        Check(atStart.decision == PacketCopyDecision::Copy,
            "video at A is copied");

        const auto inside = SelectVideoPacket(150, true, 100, 200);
        Check(inside.decision == PacketCopyDecision::Copy,
            "video inside interval is copied");

        const auto atEnd = SelectVideoPacket(200, true, 100, 200);
        Check(atEnd.decision == PacketCopyDecision::EndBoundary,
            "video at exclusive B is the stopping boundary");

        const auto afterEnd = SelectVideoPacket(201, true, 100, 200);
        Check(afterEnd.decision == PacketCopyDecision::Invalid,
            "video beyond B before seeing B is rejected");

        const auto missing = SelectVideoPacket(0, false, 100, 200);
        Check(missing.decision == PacketCopyDecision::Invalid,
            "video without PTS is rejected");
    }

    {
        const auto before = SelectAudioPacket(70, true, 20, 100, 200);
        Check(before.decision == PacketCopyDecision::Skip,
            "audio ending before A is skipped");

        const auto crossingStart = SelectAudioPacket(90, true, 20, 100, 200);
        Check(crossingStart.decision == PacketCopyDecision::Copy &&
            crossingStart.leadingTrim == 10 &&
            crossingStart.trailingTrim == 0 &&
            crossingStart.duration == 20,
            "audio crossing A retains its negative relative timestamp");

        const auto inside = SelectAudioPacket(120, true, 20, 100, 200);
        Check(inside.decision == PacketCopyDecision::Copy &&
            inside.leadingTrim == 0 && inside.trailingTrim == 0 &&
            inside.duration == 20,
            "audio fully inside interval is copied");

        const auto crossingEnd = SelectAudioPacket(190, true, 20, 100, 200);
        Check(crossingEnd.decision == PacketCopyDecision::Copy &&
            crossingEnd.leadingTrim == 0 &&
            crossingEnd.trailingTrim == 10 &&
            crossingEnd.duration == 10,
            "audio crossing B is shortened to exclusive endpoint");

        const auto after = SelectAudioPacket(200, true, 20, 100, 200);
        Check(after.decision == PacketCopyDecision::Skip,
            "audio beginning at B is skipped");

        const auto invalidDuration = SelectAudioPacket(110, true, 0, 100, 200);
        Check(invalidDuration.decision == PacketCopyDecision::Invalid,
            "audio with zero duration is rejected");

        const auto overflow = SelectAudioPacket(
            INT64_MAX - 2, true, 10, 100, 200);
        Check(overflow.decision == PacketCopyDecision::Invalid,
            "audio timestamp overflow is rejected");

        const auto missing = SelectAudioPacket(0, false, 20, 100, 200);
        Check(missing.decision == PacketCopyDecision::Invalid,
            "audio without PTS is rejected");
    }

    if (failures != 0)
        return EXIT_FAILURE;

    std::cout << "All Stage 7 packet selection tests passed.\n";
    return EXIT_SUCCESS;
}
