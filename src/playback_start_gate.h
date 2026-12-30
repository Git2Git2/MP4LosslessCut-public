#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>

// Coordinates startup so the video decoder is ready before the audio clock advances.
struct PlaybackStartGate
{
    std::atomic_bool videoReady{ false };
    std::atomic_bool audioReady{ false };
    std::atomic_bool videoFailed{ false };
    std::atomic_bool audioAvailable{ false };
    std::atomic_bool audioClockEverStarted{ false };
    std::atomic_bool released{ false };

    void Reset()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        videoReady.store(false);
        audioReady.store(false);
        videoFailed.store(false);
        audioAvailable.store(false);
        audioClockEverStarted.store(false);
        released.store(false);
    }

    void Release()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            released.store(true);
        }
        condition_.notify_all();
    }

    void SetAudioStartup(bool available, bool ready)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            audioAvailable.store(available);
            audioReady.store(ready);
        }
        condition_.notify_all();
    }

    void SetVideoStartup(bool ready, bool failed)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            videoReady.store(ready);
            videoFailed.store(failed);
        }
        condition_.notify_all();
    }

    void SetStartupFailure()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            audioAvailable.store(false);
            audioReady.store(true);
            videoFailed.store(true);
            videoReady.store(true);
        }
        condition_.notify_all();
    }

    void SetAudioClockActive(std::atomic_bool& clockActive, bool active)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            clockActive.store(active);
            if (active)
                audioClockEverStarted.store(true);
        }
        condition_.notify_all();
    }

    void RequestStop(std::atomic_bool& stopping)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping.store(true);
        }
        condition_.notify_all();
    }

    void WaitUntilReleased(const std::atomic_bool& stopping)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [&] {
            return released.load() || stopping.load();
        });
    }

    void WaitForAudioClock(const std::atomic_bool& stopping,
        const std::atomic_bool& clockActive)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [&] {
            return stopping.load() || !audioAvailable.load() ||
                clockActive.load() || audioClockEverStarted.load();
        });
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
};
