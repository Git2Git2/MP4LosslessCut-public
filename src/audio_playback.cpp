#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include "audio_playback.h"
#include "video_playback.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <limits>
#include <exception>
#include <memory>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
    void AudioDiagnostic(const wchar_t* message)
    {
        wchar_t temp[MAX_PATH]{};
        const DWORD n = GetTempPathW(MAX_PATH, temp);
        if (!n || n >= MAX_PATH) return;
        std::wstring path = temp;
        path += L"MP4LosslessCut-diagnostic.log";
        HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        SYSTEMTIME now{};
        GetLocalTime(&now);
        wchar_t line[512]{};
        const int count = swprintf_s(line, _countof(line),
            L"%04u-%02u-%02u %02u:%02u:%02u  AUDIO: %s\r\n",
            now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
            now.wSecond, message);
        if (count > 0) {
            DWORD written = 0;
            WriteFile(file, line, static_cast<DWORD>(count * sizeof(wchar_t)), &written, nullptr);
        }
        CloseHandle(file);
    }
}

namespace
{
    struct ComApartment
    {
        HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
        bool Ready() const { return SUCCEEDED(result); }
    };

    struct CodecOwner
    {
        AVCodecContext* value = nullptr;
        ~CodecOwner() { avcodec_free_context(&value); }
    };
    struct FrameOwner
    {
        AVFrame* value = av_frame_alloc();
        ~FrameOwner() { av_frame_free(&value); }
    };
    struct SwrOwner
    {
        SwrContext* value = nullptr;
        ~SwrOwner() { swr_free(&value); }
    };

    struct AudioEventOwner
    {
        HANDLE value = nullptr;
        ~AudioEventOwner() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    };
    struct WaveFormatOwner
    {
        WAVEFORMATEX* value = nullptr;
        ~WaveFormatOwner() { if (value) CoTaskMemFree(value); }
    };

    bool GetOutputSampleFormat(const WAVEFORMATEX* format, AVSampleFormat& sampleFormat)
    {
        if (!format) return false;
        GUID subFormat = GUID_NULL;
        if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
            format->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
            const auto* extensible = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format);
            subFormat = extensible->SubFormat;
        } else if (format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            subFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        } else if (format->wFormatTag == WAVE_FORMAT_PCM) {
            subFormat = KSDATAFORMAT_SUBTYPE_PCM;
        }

        if (IsEqualGUID(subFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) &&
            format->wBitsPerSample == 32) {
            sampleFormat = AV_SAMPLE_FMT_FLT;
            return true;
        }
        if (IsEqualGUID(subFormat, KSDATAFORMAT_SUBTYPE_PCM) &&
            format->wBitsPerSample == 16) {
            sampleFormat = AV_SAMPLE_FMT_S16;
            return true;
        }
        return false;
    }

    bool OpenWasapi(
        ComPtr<IAudioClient>& client,
        ComPtr<IAudioRenderClient>& render,
        HANDLE& eventHandle,
        WAVEFORMATEX*& mixFormat,
        UINT32& bufferFrames)
    {
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
            CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) return false;

        ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)))
            return false;
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(client.GetAddressOf())))) return false;
        if (FAILED(client->GetMixFormat(&mixFormat)) || !mixFormat) return false;

        const REFERENCE_TIME duration = 1000000; // 100 ms shared-mode buffer.
        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK, duration, 0, mixFormat, nullptr)))
            return false;

        eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!eventHandle || eventHandle == INVALID_HANDLE_VALUE) return false;
        if (FAILED(client->SetEventHandle(eventHandle))) return false;
        if (FAILED(client->GetBufferSize(&bufferFrames))) return false;
        if (FAILED(client->GetService(IID_PPV_ARGS(&render)))) return false;
        return true;
    }


    class PendingAudioBuffer
    {
    public:
        size_t Size() const noexcept { return size_; }
        size_t Offset() const noexcept { return offset_; }
        size_t QueuedBytes() const noexcept { return size_ - offset_; }
        const uint8_t* Data() const noexcept { return data_.get(); }

        bool PrepareAppend(size_t bytes, uint8_t*& destination)
        {
            if (bytes > (std::numeric_limits<size_t>::max)() - size_)
                return false;
            const size_t required = size_ + bytes;
            if (required <= capacity_) {
                destination = data_.get() + size_;
                return true;
            }

            const size_t queued = QueuedBytes();
            if (bytes > (std::numeric_limits<size_t>::max)() - queued)
                return false;
            const size_t needed = queued + bytes;
            if (needed <= capacity_) {
                if (queued > 0)
                    std::memmove(data_.get(), data_.get() + offset_, queued);
                size_ = queued;
                offset_ = 0;
                destination = data_.get() + size_;
                return true;
            }
            size_t newCapacity = capacity_ ? capacity_ : 4096;
            while (newCapacity < needed) {
                if (newCapacity > (std::numeric_limits<size_t>::max)() / 2) {
                    newCapacity = needed;
                    break;
                }
                newCapacity *= 2;
            }

            auto replacement = std::make_unique_for_overwrite<uint8_t[]>(newCapacity);
            if (queued > 0)
                std::memcpy(replacement.get(), data_.get() + offset_, queued);
            data_ = std::move(replacement);
            capacity_ = newCapacity;
            size_ = queued;
            offset_ = 0;
            destination = data_.get() + size_;
            return true;
        }

        void CommitAppend(size_t bytes) noexcept { size_ += bytes; }

        void Consume(size_t bytes) noexcept
        {
            offset_ += bytes;
            if (offset_ > 65536 || offset_ == size_)
                Compact();
        }

    private:
        void Compact() noexcept
        {
            const size_t queued = QueuedBytes();
            if (queued > 0)
                std::memmove(data_.get(), data_.get() + offset_, queued);
            size_ = queued;
            offset_ = 0;
        }

        std::unique_ptr<uint8_t[]> data_;
        size_t capacity_ = 0;
        size_t size_ = 0;
        size_t offset_ = 0;
    };

    bool ConvertAndAppend(
        SwrContext* resampler, int outputChannels, AVSampleFormat outputFormat,
        const uint8_t** input, int inputSamples, PendingAudioBuffer& pending)
    {
        if (outputChannels <= 0) return false;
        const int capacity = swr_get_out_samples(resampler, inputSamples);
        if (capacity < 0) return false;
        if (capacity == 0) return true;

        const int bytesPerSample = av_get_bytes_per_sample(outputFormat);
        if (bytesPerSample <= 0) return false;
        const size_t channels = static_cast<size_t>(outputChannels);
        const size_t samples = static_cast<size_t>(capacity);
        const size_t bytesPerSampleSize = static_cast<size_t>(bytesPerSample);
        if (channels > (std::numeric_limits<size_t>::max)() / bytesPerSampleSize ||
            samples > (std::numeric_limits<size_t>::max)() /
                (channels * bytesPerSampleSize))
            return false;
        const size_t maximumBytes = samples * channels * bytesPerSampleSize;
        uint8_t* appendDestination = nullptr;
        if (!pending.PrepareAppend(maximumBytes, appendDestination))
            return false;
        uint8_t* outputPlanes[] = { appendDestination };
        const int convertedSamples = swr_convert(
            resampler, outputPlanes, capacity, input, inputSamples);
        if (convertedSamples < 0)
            return false;

        const int actualBytes = av_samples_get_buffer_size(nullptr, outputChannels,
            convertedSamples, outputFormat, 1);
        if (actualBytes < 0 ||
            static_cast<size_t>(actualBytes) > maximumBytes)
            return false;
        pending.CommitAppend(static_cast<size_t>(actualBytes));
        return true;
    }

    bool FlushResampler(
        SwrContext* resampler, int outputChannels, AVSampleFormat outputFormat,
        PendingAudioBuffer& pending)
    {
        return ConvertAndAppend(resampler, outputChannels, outputFormat,
            nullptr, 0, pending);
    }

    bool DecodeAndQueue(
        AVCodecContext* codec, AVRational timeBase, int64_t streamStartTimestamp,
        double startSeconds,
        SwrContext* resampler, AVFrame* frame,
        int outputChannels, AVSampleFormat outputFormat,
        PendingAudioBuffer& pending)
    { 
        int inputSamples = frame->nb_samples;
        if (inputSamples <= 0) return true;

        const int inputRate = frame->sample_rate > 0
            ? frame->sample_rate : codec->sample_rate;
        const AVSampleFormat inputFormat = static_cast<AVSampleFormat>(frame->format);
        const int inputChannels = frame->ch_layout.nb_channels > 0
            ? frame->ch_layout.nb_channels : codec->ch_layout.nb_channels;
        const int bytesPerSample = av_get_bytes_per_sample(inputFormat);
        if (inputRate <= 0 || inputChannels <= 0 || bytesPerSample <= 0)
            return false;

        int skipSamples = 0;
        if (startSeconds > 0.0) {
            const int64_t timestamp = frame->best_effort_timestamp;
            if (timestamp == AV_NOPTS_VALUE)
                return true;
            const double frameStart = static_cast<double>(timestamp - streamStartTimestamp) *
                av_q2d(timeBase);
            const double frameEnd = frameStart +
                static_cast<double>(inputSamples) / inputRate;
            if (frameEnd <= startSeconds)
                return true;
            if (frameStart < startSeconds) {
                const double exactSkip = (startSeconds - frameStart) * inputRate;
                skipSamples = static_cast<int>(std::ceil(exactSkip - 1e-9));
                skipSamples = (std::clamp)(skipSamples, 0, inputSamples);
            }
        }
        inputSamples -= skipSamples;
        if (inputSamples <= 0) return true;

        const uint8_t** inputData =
            const_cast<const uint8_t**>(frame->extended_data);
        std::vector<const uint8_t*> trimmedInput;
        if (skipSamples > 0) {
            const bool planar = av_sample_fmt_is_planar(inputFormat) != 0;
            const int planeCount = planar ? inputChannels : 1;
            trimmedInput.resize(static_cast<size_t>(planeCount));
            const size_t byteOffset = static_cast<size_t>(skipSamples) *
                bytesPerSample * (planar ? 1u : static_cast<size_t>(inputChannels));
            for (int plane = 0; plane < planeCount; ++plane) {
                if (!frame->extended_data[plane]) return false;
                trimmedInput[static_cast<size_t>(plane)] =
                    frame->extended_data[plane] + byteOffset;
            }
            inputData = trimmedInput.data();
        }

        return ConvertAndAppend(resampler, outputChannels, outputFormat,
            inputData, inputSamples, pending);
    }
}

AudioPlayback::~AudioPlayback() { Stop(); }

bool AudioPlayback::Start(PacketQueue* packets, AVCodecParameters* parameters,
    AVRational timeBase, std::int64_t streamStartTimestamp, double startSeconds,
    PlaybackStartGate& startGate, VideoPlayback* videoPlayback, std::wstring& error)
{
    Stop();
    if (!packets || !parameters) {
        error = L"音声再生の初期化情報が不足しています。";
        return false;
    }
    stopping_.store(false);
    paused_.store(false);
    clockSeconds_.store(startSeconds);
    startGate_ = &startGate;
    videoPlayback_ = videoPlayback;
    startGate_->SetAudioClockActive(clockActive_, false);
    packets_ = packets;
    controlEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!controlEvent_) {
        packets_ = nullptr;
        videoPlayback_ = nullptr;
        error = L"音声制御イベントを作成できません。";
        return false;
    }
    try {
        worker_ = std::thread(&AudioPlayback::Run, this, packets, parameters,
            timeBase, streamStartTimestamp, startSeconds);
    } catch (...) {
        CloseHandle(controlEvent_);
        controlEvent_ = nullptr;
        packets_ = nullptr;
        videoPlayback_ = nullptr;
        error = L"音声再生スレッドを開始できません。";
        return false;
    }
    return true;
}

void AudioPlayback::TogglePause()
{
    {
        std::lock_guard<std::mutex> lock(pauseMutex_);
        paused_.store(!paused_.load());
    }
    pauseCondition_.notify_all();
    if (controlEvent_) SetEvent(controlEvent_);
}

void AudioPlayback::RequestStop()
{
    {
        std::lock_guard<std::mutex> lock(pauseMutex_);
        if (startGate_)
            startGate_->RequestStop(stopping_);
        else
            stopping_.store(true);
    }
    pauseCondition_.notify_all();
    if (controlEvent_) SetEvent(controlEvent_);
}

void AudioPlayback::Join()
{
    if (worker_.joinable()) worker_.join();
    if (controlEvent_) { CloseHandle(controlEvent_); controlEvent_ = nullptr; }
    startGate_ = nullptr;
    videoPlayback_ = nullptr;
    packets_ = nullptr;
}

void AudioPlayback::Stop()
{
    if (packets_) packets_->Close(true);
    RequestStop();
    Join();
}

void AudioPlayback::Run(PacketQueue* packets, AVCodecParameters* parameters,
    AVRational timeBase, std::int64_t streamStartTimestamp, double startSeconds)
{
    struct StartupStatus
    {
        PlaybackStartGate* gate = nullptr;
        PacketQueue* packets = nullptr;
        ~StartupStatus()
        {
            if (gate)
                gate->SetAudioStartup(false, true);
            if (packets)
                packets->Close(true);
        }
        void MarkReady(bool hasAudio)
        {
            if (gate)
                gate->SetAudioStartup(hasAudio, true);
        }
    } startup{ startGate_, packets };

    try {
    ComApartment apartment;
    if (!apartment.Ready()) { AudioDiagnostic(L"COM initialization failed"); return; }

    const AVCodec* decoder = avcodec_find_decoder(parameters->codec_id);
    if (!decoder) return;

    CodecOwner codec;
    codec.value = avcodec_alloc_context3(decoder);
    FrameOwner frame;
    if (!codec.value || !frame.value) return;
    if (avcodec_parameters_to_context(codec.value, parameters) < 0 ||
        avcodec_open2(codec.value, decoder, nullptr) < 0) return;
    if (startSeconds > 0.0) avcodec_flush_buffers(codec.value);

    ComPtr<IAudioClient> audioClient;
    ComPtr<IAudioRenderClient> renderClient;
    AudioEventOwner audioEvent;
    WaveFormatOwner mixFormat;
    UINT32 bufferFrames = 0;
    const bool wasapiReady = OpenWasapi(audioClient, renderClient,
        audioEvent.value, mixFormat.value, bufferFrames);
    if (!wasapiReady) {
        AudioDiagnostic(L"WASAPI initialization failed");
        return;
    }

    AVSampleFormat outputFormat{};
    if (!GetOutputSampleFormat(mixFormat.value, outputFormat) ||
        mixFormat.value->nChannels == 0 || mixFormat.value->nSamplesPerSec == 0 ||
        mixFormat.value->nBlockAlign == 0) {
        AudioDiagnostic(L"unsupported WASAPI mix format");
        return;
    }
    const int outputBytesPerSample = av_get_bytes_per_sample(outputFormat);
    if (outputBytesPerSample <= 0 ||
        mixFormat.value->nBlockAlign !=
            mixFormat.value->nChannels * outputBytesPerSample) {
        AudioDiagnostic(L"inconsistent WASAPI sample alignment");
        return;
    }

    AVChannelLayout inputLayout{};
    if (codec.value->ch_layout.nb_channels > 0) {
        if (av_channel_layout_copy(&inputLayout, &codec.value->ch_layout) < 0) {
            return;
        }
    } else {
        av_channel_layout_default(&inputLayout, 2);
    }
    AVChannelLayout outputLayout{};
    av_channel_layout_default(&outputLayout, mixFormat.value->nChannels);

    SwrOwner resampler;
    if (swr_alloc_set_opts2(&resampler.value,
        &outputLayout, outputFormat, static_cast<int>(mixFormat.value->nSamplesPerSec),
        &inputLayout, codec.value->sample_fmt, codec.value->sample_rate,
        0, nullptr) < 0 || !resampler.value || swr_init(resampler.value) < 0) {
        av_channel_layout_uninit(&outputLayout);
        av_channel_layout_uninit(&inputLayout);
        AudioDiagnostic(L"resampler initialization failed");
        return;
    }
    av_channel_layout_uninit(&outputLayout);
    av_channel_layout_uninit(&inputLayout);

    startup.MarkReady(true);
    if (startGate_)
        startGate_->WaitUntilReleased(stopping_);
    if (stopping_.load()) {
        return;
    }

    const size_t bytesPerFrame = mixFormat.value->nBlockAlign;
    const size_t maxQueuedBytes = static_cast<size_t>(mixFormat.value->nSamplesPerSec) *
        bytesPerFrame / 2; // Bound queued audio to approximately 500 ms.
    PendingAudioBuffer pending;
    bool inputEnded = false;
    bool decoderFlushed = false;
    bool clientStarted = false;
    bool clientPaused = false;
    uint64_t submittedFrames = 0;
    uint64_t lastPlayedFrames = 0;

    auto queuedBytes = [&]() -> size_t { return pending.QueuedBytes(); };

    while (!stopping_.load()) {
        if (paused_.load()) {
            if (clientStarted && !clientPaused) {
                audioClient->Stop();
                clientPaused = true;
            }
            std::unique_lock<std::mutex> lock(pauseMutex_);
            pauseCondition_.wait(lock, [&] {
                return stopping_.load() || !paused_.load();
            });
            continue;
        }
        if (clientPaused) {
            if (FAILED(audioClient->Start())) break;
            clientPaused = false;
            if (videoPlayback_)
                videoPlayback_->NotifyAudioClockChanged();
        }

        // Decode one packet at a time. If send_packet reports EAGAIN, drain
        // decoder output and retry the same still-owned packet.
        auto drainDecoder = [&](bool& reachedEof) -> bool {
            reachedEof = false;
            while (!stopping_.load()) {
                const int receiveResult = avcodec_receive_frame(codec.value, frame.value);
                if (receiveResult == AVERROR(EAGAIN)) return true;
                if (receiveResult == AVERROR_EOF) {
                    reachedEof = true;
                    return true;
                }
                if (receiveResult < 0 ||
                    !DecodeAndQueue(codec.value, timeBase, streamStartTimestamp,
                        startSeconds, resampler.value, frame.value, mixFormat.value->nChannels,
                        outputFormat, pending))
                    return false;
                av_frame_unref(frame.value);
            }
            return true;
        };

        PacketQueue::Item packet;
        bool inputQueueEmpty = false;
        while (!inputEnded && !stopping_.load() && !paused_.load() &&
            queuedBytes() < maxQueuedBytes) {
            const auto popResult = packets
                ? packets->TryPop(packet, stopping_)
                : PacketQueue::TryPopResult::Closed;
            if (popResult == PacketQueue::TryPopResult::Empty) {
                inputQueueEmpty = true;
                break;
            }
            if (popResult == PacketQueue::TryPopResult::Closed) {
                inputEnded = true;
                break;
            }

            bool packetAccepted = false;
            while (!stopping_.load() && !packetAccepted) {
                const int sendResult = avcodec_send_packet(codec.value, &packet.packet);
                if (sendResult == AVERROR(EAGAIN)) {
                    bool reachedEof = false;
                    if (!drainDecoder(reachedEof) || reachedEof) {
                        AudioDiagnostic(L"decoder could not accept a pending audio packet");
                        inputEnded = true;
                        break;
                    }
                    continue;
                }
                if (sendResult < 0) {
                    AudioDiagnostic(L"audio packet submission failed");
                    inputEnded = true;
                    break;
                }

                packetAccepted = true;
                bool reachedEof = false;
                if (!drainDecoder(reachedEof)) {
                    AudioDiagnostic(L"audio frame decoding failed");
                    inputEnded = true;
                } else if (reachedEof) {
                    inputEnded = true;
                }
            }
        }

        if (inputEnded && !decoderFlushed && !stopping_.load()) {
            bool flushAccepted = false;
            while (!stopping_.load() && !flushAccepted) {
                const int flushResult = avcodec_send_packet(codec.value, nullptr);
                if (flushResult == AVERROR(EAGAIN)) {
                    bool reachedEof = false;
                    if (!drainDecoder(reachedEof)) {
                        AudioDiagnostic(L"audio decoder drain failed before flush");
                        break;
                    }
                    if (reachedEof) {
                        flushAccepted = true;
                        break;
                    }
                    continue;
                }
                if (flushResult == AVERROR_EOF) {
                    flushAccepted = true;
                    break;
                }
                if (flushResult < 0) {
                    AudioDiagnostic(L"audio decoder flush submission failed");
                    break;
                }
                flushAccepted = true;
            }

            if (flushAccepted) {
                bool reachedEof = false;
                if (!drainDecoder(reachedEof))
                    AudioDiagnostic(L"audio decoder final drain failed");
            }
            if (!FlushResampler(resampler.value, mixFormat.value->nChannels,
                outputFormat, pending)) {
                AudioDiagnostic(L"resampler flush failed");
                break;
            }
            decoderFlushed = true;
        }

        if (!clientStarted &&
            (queuedBytes() >= bytesPerFrame * static_cast<size_t>(mixFormat.value->nSamplesPerSec / 10) ||
             (inputEnded && queuedBytes() > 0))) {
            if (FAILED(audioClient->Start())) break;
            clientStarted = true;
            startGate_->SetAudioClockActive(clockActive_, true);
            if (videoPlayback_)
                videoPlayback_->NotifyAudioClockChanged();
        }

        HANDLE waitHandles[3] = { controlEvent_, nullptr, nullptr };
        DWORD waitCount = 1;
        if (clientStarted)
            waitHandles[waitCount++] = audioEvent.value;
        const bool waitForPackets = !inputEnded && queuedBytes() < maxQueuedBytes;
        if (waitForPackets)
            waitHandles[waitCount++] = packets->DataReadyEvent();
        const DWORD waitResult = WaitForMultipleObjects(
            waitCount, waitHandles, FALSE, INFINITE);
        if (waitResult == WAIT_FAILED) break;
        if (waitResult == WAIT_OBJECT_0)
            continue;
        if (!clientStarted || waitResult != WAIT_OBJECT_0 + 1)
            continue;

        {
            UINT32 padding = 0;
            if (FAILED(audioClient->GetCurrentPadding(&padding))) break;
            const UINT32 available = padding < bufferFrames ? bufferFrames - padding : 0;
            const size_t queuedFrames = queuedBytes() / bytesPerFrame;
            const UINT32 framesToWrite = static_cast<UINT32>(
                std::min<size_t>(available, queuedFrames));
            if (framesToWrite > 0) {
                BYTE* destination = nullptr;
                if (FAILED(renderClient->GetBuffer(framesToWrite, &destination))) break;
                const size_t bytesToWrite = static_cast<size_t>(framesToWrite) * bytesPerFrame;
                std::memcpy(destination, pending.Data() + pending.Offset(), bytesToWrite);
                if (FAILED(renderClient->ReleaseBuffer(framesToWrite, 0))) break;
                pending.Consume(bytesToWrite);
                submittedFrames += framesToWrite;
            }

            UINT32 currentPadding = 0;
            if (SUCCEEDED(audioClient->GetCurrentPadding(&currentPadding))) {
                const uint64_t sampledFrames = submittedFrames > currentPadding
                    ? submittedFrames - currentPadding : 0;
                lastPlayedFrames = (std::max)(lastPlayedFrames, sampledFrames);
                clockSeconds_.store(startSeconds + static_cast<double>(lastPlayedFrames) / mixFormat.value->nSamplesPerSec);
            }
            if (inputEnded && decoderFlushed && queuedBytes() == 0 && currentPadding == 0)
                break;
        } 
        if (!clientStarted && inputEnded && decoderFlushed && queuedBytes() == 0)
            break;
    }

    startGate_->SetAudioClockActive(clockActive_, false);
    if (videoPlayback_)
        videoPlayback_->NotifyAudioClockChanged();
    if (clientStarted) audioClient->Stop();
    } catch (const std::exception&) {
        startGate_->SetAudioClockActive(clockActive_, false);
        if (videoPlayback_)
            videoPlayback_->NotifyAudioClockChanged();
        AudioDiagnostic(L"worker caught a standard C++ exception");
    } catch (...) {
        if (startGate_)
            startGate_->SetAudioClockActive(clockActive_, false);
        else
            clockActive_.store(false);
        if (videoPlayback_)
            videoPlayback_->NotifyAudioClockChanged();
        AudioDiagnostic(L"worker caught an unknown exception");
    }
}
