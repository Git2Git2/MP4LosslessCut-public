#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
}

enum class DecoderLoopStatus
{
    Drained,
    Stopped,
    Failed
};

struct DecoderLoopResult
{
    DecoderLoopStatus status = DecoderLoopStatus::Drained;
    int error = 0;
    unsigned int frames = 0;
};

// Drain every available frame before submitting another compressed packet.
// The callback owns frame interpretation; this helper always unreferences it.
template <typename ShouldStop, typename OnFrame>
DecoderLoopResult DrainDecoderFrames(AVCodecContext* codec, AVFrame* frame,
    ShouldStop&& shouldStop, OnFrame&& onFrame)
{
    unsigned int frames = 0;
    for (;;) {
        if (shouldStop())
            return { DecoderLoopStatus::Stopped, 0, frames };
        const int result = avcodec_receive_frame(codec, frame);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
            return { DecoderLoopStatus::Drained, result, frames };
        if (result < 0)
            return { DecoderLoopStatus::Failed, result, frames };
        ++frames;
        const bool keepGoing = onFrame(frame);
        av_frame_unref(frame);
        if (!keepGoing)
            return { DecoderLoopStatus::Stopped, 0, frames };
    }
}

template <typename ShouldStop, typename OnFrame>
DecoderLoopResult SubmitDecoderPacket(AVCodecContext* codec, const AVPacket* packet,
    AVFrame* frame, ShouldStop&& shouldStop, OnFrame&& onFrame)
{
    for (;;) {
        if (shouldStop())
            return { DecoderLoopStatus::Stopped, 0 };
        const int sent = avcodec_send_packet(codec, packet);
        if (sent == AVERROR(EAGAIN)) {
            const auto drained = DrainDecoderFrames(codec, frame,
                shouldStop, onFrame);
            if (drained.status != DecoderLoopStatus::Drained)
                return drained;
            if (drained.frames == 0)
                return { DecoderLoopStatus::Failed, AVERROR(EAGAIN) };
            continue;
        }
        if (sent < 0)
            return { DecoderLoopStatus::Failed, sent };

        return DrainDecoderFrames(codec, frame, shouldStop, onFrame);
    }
}

template <typename ShouldStop, typename OnFrame>
DecoderLoopResult FlushDecoder(AVCodecContext* codec, AVFrame* frame,
    ShouldStop&& shouldStop, OnFrame&& onFrame)
{
    for (;;) {
        if (shouldStop())
            return { DecoderLoopStatus::Stopped, 0 };
        const int sent = avcodec_send_packet(codec, nullptr);
        if (sent == AVERROR(EAGAIN)) {
            const auto drained = DrainDecoderFrames(codec, frame,
                shouldStop, onFrame);
            if (drained.status != DecoderLoopStatus::Drained)
                return drained;
            if (drained.error == AVERROR_EOF)
                return drained;
            if (drained.frames == 0)
                return { DecoderLoopStatus::Failed, AVERROR(EAGAIN), 0 };
            continue;
        }
        if (sent < 0 && sent != AVERROR_EOF)
            return { DecoderLoopStatus::Failed, sent };

        const auto drained = DrainDecoderFrames(codec, frame, shouldStop, onFrame);
        if (drained.status != DecoderLoopStatus::Drained)
            return drained;
        // Once flushing has begun, receive_frame must continue to EOF.
        // EAGAIN here would leave delayed frames unaccounted for.
        if (drained.error != AVERROR_EOF)
            return { DecoderLoopStatus::Failed,
                drained.error == 0 ? AVERROR(EAGAIN) : drained.error, drained.frames };
        return drained;
    }
}


extern "C" {
#include <libavformat/avformat.h>
}

enum class VideoPacketLoopStatus
{
    EndOfFile,
    Stopped,
    Failed
};

struct VideoPacketLoopResult
{
    VideoPacketLoopStatus status = VideoPacketLoopStatus::Stopped;
    int error = 0;
    bool decoderFailure = false;
};

// Owns each packet from av_read_frame until it has been submitted or skipped.
// The caller decides when a completed packet is sufficient to stop scanning.
template <typename ShouldStop, typename ShouldStopAfterPacket, typename OnFrame>
VideoPacketLoopResult DecodeVideoPackets(AVFormatContext* format, int videoStreamIndex,
    AVCodecContext* codec, AVPacket* packet, AVFrame* frame,
    ShouldStop&& shouldStop, ShouldStopAfterPacket&& shouldStopAfterPacket,
    OnFrame&& onFrame)
{
    for (;;) {
        if (shouldStop())
            return { VideoPacketLoopStatus::Stopped, 0, false };

        const int readResult = av_read_frame(format, packet);
        if (readResult == AVERROR_EOF)
            return { VideoPacketLoopStatus::EndOfFile, readResult, false };
        if (readResult < 0)
            return { VideoPacketLoopStatus::Failed, readResult, false };

        if (packet->stream_index == videoStreamIndex) {
            const auto decoded = SubmitDecoderPacket(codec, packet, frame,
                shouldStop, onFrame);
            av_packet_unref(packet);
            if (decoded.status == DecoderLoopStatus::Failed)
                return { VideoPacketLoopStatus::Failed, decoded.error, true };
            if (decoded.status == DecoderLoopStatus::Stopped)
                return { VideoPacketLoopStatus::Stopped, 0, false };
        } else {
            av_packet_unref(packet);
        }

        if (shouldStopAfterPacket())
            return { VideoPacketLoopStatus::Stopped, 0, false };
    }
}
