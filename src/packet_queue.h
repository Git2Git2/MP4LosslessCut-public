#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>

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

    PacketQueue() = default;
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

        queue_.emplace_back();
        Item& item = queue_.back();
        av_packet_move_ref(&item.packet, packet);
        item.bytes = packetBytes;
        bytes_ += packetBytes;
        lock.unlock();
        condition_.notify_all();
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
        condition_.notify_all();
        return true;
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
    }

    void Reset()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.clear();
            bytes_ = 0;
            closed_ = false;
        }
        condition_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<Item> queue_;
    std::size_t bytes_ = 0;
    bool closed_ = false;
};
