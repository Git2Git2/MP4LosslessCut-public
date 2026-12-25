#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include "audio_playback.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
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
    int InterruptAudioIo(void* opaque) noexcept
    {
        const auto* stopping = static_cast<const std::atomic_bool*>(opaque);
        return stopping && stopping->load() ? 1 : 0;
    }

    std::string ToUtf8Path(const std::wstring& path)
    {
        const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (size <= 1) return {};
        std::string result(static_cast<size_t>(size), '\0');
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, result.data(), size, nullptr, nullptr)) return {};
        result.pop_back();
        return result;
    }

    struct ComApartment
    {
        HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
        bool Ready() const { return SUCCEEDED(result); }
    };

    struct FormatOwner
    {
        AVFormatContext* value = nullptr;
        ~FormatOwner() { if (value) avformat_close_input(&value); }
    };
    struct CodecOwner
    {
        AVCodecContext* value = nullptr;
        ~CodecOwner() { avcodec_free_context(&value); }
    };
    struct PacketOwner
    {
        AVPacket* value = av_packet_alloc();
        ~PacketOwner() { av_packet_free(&value); }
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

    bool ConvertAndAppend(
        SwrContext* resampler, int outputChannels, AVSampleFormat outputFormat,
        const uint8_t** input, int inputSamples, std::vector<uint8_t>& pending)
    {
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
        const size_t oldSize = pending.size();
        if (maximumBytes > pending.max_size() - oldSize)
            return false;

        pending.resize(oldSize + maximumBytes);
        uint8_t* outputPlanes[] = { pending.data() + oldSize };
        const int convertedSamples = swr_convert(
            resampler, outputPlanes, capacity, input, inputSamples);
        if (convertedSamples < 0) {
            pending.resize(oldSize);
            return false;
        }

        const int actualBytes = av_samples_get_buffer_size(nullptr, outputChannels,
            convertedSamples, outputFormat, 1);
        if (actualBytes < 0 ||
            static_cast<size_t>(actualBytes) > maximumBytes) {
            pending.resize(oldSize);
            return false;
        }
        pending.resize(oldSize + static_cast<size_t>(actualBytes));
        return true;
    }

    bool FlushResampler(
        SwrContext* resampler, int outputChannels, AVSampleFormat outputFormat,
        std::vector<uint8_t>& pending)
    {
        return ConvertAndAppend(resampler, outputChannels, outputFormat,
            nullptr, 0, pending);
    }

    bool DecodeAndQueue(
        AVCodecContext* codec, AVStream* stream, double startSeconds,
        SwrContext* resampler, AVFrame* frame,
        int outputChannels, AVSampleFormat outputFormat,
        std::vector<uint8_t>& pending)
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
            const int64_t streamStart = stream->start_time != AV_NOPTS_VALUE
                ? stream->start_time : 0;
            const double frameStart = static_cast<double>(timestamp - streamStart) *
                av_q2d(stream->time_base);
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

bool AudioPlayback::Start(const std::wstring& path, double startSeconds,
    PlaybackStartGate* startGate, std::wstring& error)
{
    Stop();
    if (path.empty()) {
        error = L"音声再生用のファイルパスが空です。";
        return false;
    }
    stopping_.store(false);
    paused_.store(false);
    clockSeconds_.store(startSeconds);
    clockActive_.store(false);
    startGate_ = startGate;
    try {
        worker_ = std::thread(&AudioPlayback::Run, this, path, startSeconds);
    } catch (...) {
        error = L"音声再生スレッドを開始できません。";
        return false;
    }
    return true;
}

void AudioPlayback::TogglePause()
{
    paused_.store(!paused_.load());
}

void AudioPlayback::Stop()
{
    stopping_.store(true);
    if (worker_.joinable()) worker_.join();
    startGate_ = nullptr;
}

void AudioPlayback::Run(std::wstring path, double startSeconds)
{
    struct StartupStatus
    {
        PlaybackStartGate* gate = nullptr;
        bool ready = false;
        ~StartupStatus()
        {
            if (gate) {
                gate->audioAvailable.store(false);
                if (!ready) gate->audioReady.store(true);
            }
        }
        void MarkReady(bool hasAudio)
        {
            if (gate) {
                gate->audioAvailable.store(hasAudio);
                gate->audioReady.store(true);
            }
            ready = true;
        }
    } startup{ startGate_ };

    try {
    ComApartment apartment;
    if (!apartment.Ready()) { AudioDiagnostic(L"COM initialization failed"); return; }

    const std::string utf8 = ToUtf8Path(path);
    if (utf8.empty()) { AudioDiagnostic(L"path conversion failed"); return; }

    FormatOwner format;
    format.value = avformat_alloc_context();
    if (!format.value) {
        AudioDiagnostic(L"could not allocate input context");
        return;
    }
    format.value->interrupt_callback.callback = InterruptAudioIo;
    format.value->interrupt_callback.opaque = &stopping_;
    if (avformat_open_input(&format.value, utf8.c_str(), nullptr, nullptr) < 0) {
        AudioDiagnostic(L"could not open input"); return;
    }
    if (avformat_find_stream_info(format.value, nullptr) < 0) { AudioDiagnostic(L"stream info failed"); return; }

    const int audioIndex = av_find_best_stream(format.value, AVMEDIA_TYPE_AUDIO,
        -1, -1, nullptr, 0);
    if (audioIndex < 0) return;
    AVStream* stream = format.value->streams[audioIndex];
    if (startSeconds > 0.0) {
        const int64_t target = static_cast<int64_t>(startSeconds * AV_TIME_BASE);
        if (av_seek_frame(format.value, -1, target, AVSEEK_FLAG_BACKWARD) < 0) {
            AudioDiagnostic(L"seek to requested position failed"); return;
        }
    }
    for (unsigned int i = 0; i < format.value->nb_streams; ++i) {
        if (format.value->streams[i] && static_cast<int>(i) != audioIndex)
            format.value->streams[i]->discard = AVDISCARD_ALL;
    }
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!decoder) return;

    CodecOwner codec;
    codec.value = avcodec_alloc_context3(decoder);
    PacketOwner packet;
    FrameOwner frame;
    if (!codec.value || !packet.value || !frame.value) return;
    if (avcodec_parameters_to_context(codec.value, stream->codecpar) < 0 ||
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
    while (startGate_ && !stopping_.load() && !startGate_->released.load())
        Sleep(2);
    if (stopping_.load()) {
        return;
    }

    const size_t bytesPerFrame = mixFormat.value->nBlockAlign;
    const size_t maxQueuedBytes = static_cast<size_t>(mixFormat.value->nSamplesPerSec) *
        bytesPerFrame / 2; // Bound queued audio to approximately 500 ms.
    std::vector<uint8_t> pending;
    size_t pendingOffset = 0;
    bool inputEnded = false;
    bool decoderFlushed = false;
    bool clientStarted = false;
    bool clientPaused = false;
    uint64_t submittedFrames = 0;

    auto queuedBytes = [&]() -> size_t { return pending.size() - pendingOffset; };
    auto compactQueue = [&]() {
        if (pendingOffset > 0 && (pendingOffset > 65536 || pendingOffset == pending.size())) {
            pending.erase(pending.begin(), pending.begin() + static_cast<ptrdiff_t>(pendingOffset));
            pendingOffset = 0;
        }
    };

    while (!stopping_.load()) {
        if (paused_.load()) {
            if (clientStarted && !clientPaused) {
                audioClient->Stop();
                clientPaused = true;
            }
            WaitForSingleObject(audioEvent.value, 20);
            continue;
        }
        if (clientPaused) {
            if (FAILED(audioClient->Start())) break;
            clientPaused = false;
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
                    !DecodeAndQueue(codec.value, stream, startSeconds,
                        resampler.value, frame.value, mixFormat.value->nChannels,
                        outputFormat, pending))
                    return false;
                av_frame_unref(frame.value);
            }
            return true;
        };

        while (!inputEnded && !stopping_.load() && !paused_.load() &&
            queuedBytes() < maxQueuedBytes) {
            const int readResult = av_read_frame(format.value, packet.value);
            if (readResult < 0) {
                inputEnded = true;
                if (readResult != AVERROR_EOF)
                    AudioDiagnostic(L"input read failed before end of file");
                break;
            }

            if (packet.value->stream_index != audioIndex) {
                av_packet_unref(packet.value);
                continue;
            }

            bool packetAccepted = false;
            while (!stopping_.load() && !packetAccepted) {
                const int sendResult = avcodec_send_packet(codec.value, packet.value);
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
                av_packet_unref(packet.value);
                bool reachedEof = false;
                if (!drainDecoder(reachedEof)) {
                    AudioDiagnostic(L"audio frame decoding failed");
                    inputEnded = true;
                } else if (reachedEof) {
                    inputEnded = true;
                }
            }
            if (!packetAccepted)
                av_packet_unref(packet.value);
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
            clockActive_.store(true);
        }

        if (clientStarted) {
            const DWORD waitResult = WaitForSingleObject(audioEvent.value, 20);
            if (waitResult == WAIT_FAILED) break;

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
                std::memcpy(destination, pending.data() + pendingOffset, bytesToWrite);
                if (FAILED(renderClient->ReleaseBuffer(framesToWrite, 0))) break;
                pendingOffset += bytesToWrite;
                submittedFrames += framesToWrite;
                compactQueue();
            }

            UINT32 currentPadding = 0;
            if (SUCCEEDED(audioClient->GetCurrentPadding(&currentPadding))) {
                const uint64_t playedFrames = submittedFrames > currentPadding
                    ? submittedFrames - currentPadding : 0;
                clockSeconds_.store(startSeconds + static_cast<double>(playedFrames) / mixFormat.value->nSamplesPerSec);
            }
            if (inputEnded && decoderFlushed && queuedBytes() == 0 && currentPadding == 0)
                break;
        } else if (inputEnded && decoderFlushed && queuedBytes() == 0) {
            break;
        }
    }

    clockActive_.store(false);
    if (clientStarted) audioClient->Stop();
    } catch (const std::exception&) {
        clockActive_.store(false);
        AudioDiagnostic(L"worker caught a standard C++ exception");
    } catch (...) {
        clockActive_.store(false);
        AudioDiagnostic(L"worker caught an unknown exception");
    }
}
