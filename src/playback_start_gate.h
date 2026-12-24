#pragma once
#include <atomic>

// Coordinates startup so the video decoder is ready before the audio clock advances.
struct PlaybackStartGate
{
    std::atomic_bool videoReady{ false };
    std::atomic_bool audioReady{ false };
    std::atomic_bool videoFailed{ false };
    std::atomic_bool audioAvailable{ false };
    std::atomic_bool released{ false };

    void Reset()
    {
        videoReady.store(false);
        audioReady.store(false);
        videoFailed.store(false);
        audioAvailable.store(false);
        released.store(false);
    }
};
