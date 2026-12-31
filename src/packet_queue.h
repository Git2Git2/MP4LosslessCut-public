#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern "C" {
#include <libavcodec/packet.h>
}

// A bounded, single-producer/single-consumer packet queue.
// Packet payloads are transferred by reference; no packet data is copied.
class PacketQueue
{
public:
    struct Item
    {
        AVPacket packet{};
        std::size_t bytes = 0;

        Item() = default;
        Item(const Item&) = delete;
        Item& operator=(const Item&) = delete;

        Item(Item&& other) noexcept
            : bytes(std::exchange(other.bytes, 0))
        {
            av_packet_move_ref(&packet, &other.packet);
        }

        Item& operator=(Item&& other) noexcept
        {
            if (this != &other) {
                av_packet_unref(&packet);
                av_packet_move_ref(&packet, &other.packet);
                bytes = std::exchange(other.bytes, 0);
            }
            return *this;
        }

        ~Item() { av_packet_unref(&packet); }
    };

    enum class TryPopResult { Item, Empty, Closed };

    PacketQueue() = default;
    ~PacketQueue() { if (dataReadyEvent_) CloseHandle(dataReadyEvent_); }
    PacketQueue(const PacketQueue&) = delete;
    PacketQueue& operator=(const PacketQueue&) = delete;

    bool Push(AVPacket* packet, const std::atomic_bool& stopping,
        std::size_t maxBytes, std::size_t maxPackets)
    {
        if (!packet || maxPackets == 0)
            return false;

        const std::size_t packetBytes =
            packet->size > 0 ? static_cast<std::size_t>(packet->size) : 0;

        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [&] {
            return closed_ || stopping.load() || queue_.empty() ||
                (queue_.size() < maxPackets &&
                    bytes_ <= maxBytes &&
                    packetBytes <= maxBytes - bytes_);
        });

        if (closed_ || stopping.load())
            return false;

        const bool queueWasEmpty = queue_.empty();
        queue_.emplace_back();
        Item& item = queue_.back();
        av_packet_move_ref(&item.packet, packet);
        item.bytes = packetBytes;
        bytes_ += packetBytes;
        const bool notifyCondition = dataReadyEvent_ == nullptr;
        const bool signalDataReady = dataReadyEvent_ != nullptr && queueWasEmpty;
        lock.unlock();
        if (notifyCondition) condition_.notify_one();
        if (signalDataReady) SetEvent(dataReadyEvent_);
        return true;
    }

    bool Pop(Item& item, const std::atomic_bool& stopping)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [&] {
            return stopping.load() || closed_ || !queue_.empty();
        });

        if (stopping.load() || queue_.empty())
            return false;

        item = std::move(queue_.front());
        bytes_ -= item.bytes;
        queue_.pop_front();
        lock.unlock();
        condition_.notify_one();
        return true;
    }

    bool EnableDataReadyEvent()
    {
        if (dataReadyEvent_) return true;
        dataReadyEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return dataReadyEvent_ != nullptr;
    }

    HANDLE DataReadyEvent() const noexcept { return dataReadyEvent_; }

    TryPopResult TryPop(Item& item, const std::atomic_bool& stopping)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (stopping.load()) return TryPopResult::Closed;
        if (queue_.empty())
            return closed_ ? TryPopResult::Closed : TryPopResult::Empty;
        item = std::move(queue_.front());
        bytes_ -= item.bytes;
        queue_.pop_front();
        lock.unlock();
        condition_.notify_one();
        return TryPopResult::Item;
    }

    void Close(bool discardQueuedPackets)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
            if (discardQueuedPackets) {
                queue_.clear();
                bytes_ = 0;
            }
        }
        condition_.notify_all();
        if (dataReadyEvent_) SetEvent(dataReadyEvent_);
    }

    void Reset()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.clear();
            bytes_ = 0;
            closed_ = false;
            if (dataReadyEvent_) ResetEvent(dataReadyEvent_);
        }
        condition_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<Item> queue_;
    std::size_t bytes_ = 0;
    bool closed_ = false;
    HANDLE dataReadyEvent_ = nullptr;
};
