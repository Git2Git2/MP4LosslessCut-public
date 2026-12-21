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
    std::string ToUtf8Path(const std::wstring& path)
    {
        const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (size <= 1) return {};
        std::vector<char> buffer(static_cast<size_t>(size));
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, buffer.data(), size, nullptr, nullptr)) return {};
        return std::string(buffer.data());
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

    bool FlushResampler(
        SwrContext* resampler, int outputChannels, AVSampleFormat outputFormat,
        std::vector<uint8_t>& pending)
    {
        const int capacity = swr_get_out_samples(resampler, 0);
        if (capacity <= 0) return true;
        uint8_t* converted = nullptr;
        int lineSize = 0;
        if (av_samples_alloc(&converted, &lineSize, outputChannels, capacity,
            outputFormat, 1) < 0) return false;
        uint8_t* outputPlanes[] = { converted };
        const int samples = swr_convert(resampler, outputPlanes, capacity, nullptr, 0);
        if (samples < 0) {
            av_freep(&converted);
            return false;
        }
        const int bytes = av_samples_get_buffer_size(nullptr, outputChannels,
            samples, outputFormat, 1);
        if (bytes > 0)
            pending.insert(pending.end(), converted, converted + bytes);
        av_freep(&converted);
        return true;
    }

    bool DecodeAndQueue(
        AVCodecContext* codec, SwrContext* resampler, AVFrame* frame,
        int outputChannels, AVSampleFormat outputFormat,
        std::vector<uint8_t>& pending)
    {
        const int capacity = swr_get_out_samples(resampler, frame->nb_samples);
        if (capacity <= 0) return true;

        uint8_t* converted = nullptr;
        int lineSize = 0;
        if (av_samples_alloc(&converted, &lineSize, outputChannels, capacity,
            outputFormat, 1) < 0) return false;

        uint8_t* outputPlanes[] = { converted };
        const int samples = swr_convert(resampler, outputPlanes, capacity,
            const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
        if (samples < 0) {
            av_freep(&converted);
            return false;
        }

        const int bytes = av_samples_get_buffer_size(nullptr, outputChannels,
            samples, outputFormat, 1);
        if (bytes > 0)
            pending.insert(pending.end(), converted, converted + bytes);
        av_freep(&converted);
        return true;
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
    AudioDiagnostic(L"worker started");
    ComApartment apartment;
    if (!apartment.Ready()) { AudioDiagnostic(L"COM initialization failed"); return; }

    const std::string utf8 = ToUtf8Path(path);
    if (utf8.empty()) { AudioDiagnostic(L"path conversion failed"); return; }

    FormatOwner format;
    if (avformat_open_input(&format.value, utf8.c_str(), nullptr, nullptr) < 0) {
        AudioDiagnostic(L"could not open input"); return;
    }
    if (avformat_find_stream_info(format.value, nullptr) < 0) { AudioDiagnostic(L"stream info failed"); return; }

    const int audioIndex = av_find_best_stream(format.value, AVMEDIA_TYPE_AUDIO,
        -1, -1, nullptr, 0);
    if (audioIndex < 0) { AudioDiagnostic(L"no audio stream; video-only playback"); return; }
    AudioDiagnostic(L"audio stream found");
    AVStream* stream = format.value->streams[audioIndex];
    if (startSeconds > 0.0) {
        const int64_t target = static_cast<int64_t>(startSeconds * AV_TIME_BASE);
        if (av_seek_frame(format.value, -1, target, AVSEEK_FLAG_BACKWARD) < 0) {
            AudioDiagnostic(L"seek to requested position failed"); return;
        }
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
    HANDLE audioEvent = nullptr;
    WAVEFORMATEX* mixFormat = nullptr;
    UINT32 bufferFrames = 0;
    const bool wasapiReady = OpenWasapi(audioClient, renderClient,
        audioEvent, mixFormat, bufferFrames);
    if (!wasapiReady) {
        AudioDiagnostic(L"WASAPI initialization failed");
        if (mixFormat) CoTaskMemFree(mixFormat);
        if (audioEvent) CloseHandle(audioEvent);
        return;
    }
    AudioDiagnostic(L"WASAPI initialized");

    AVSampleFormat outputFormat{};
    if (!GetOutputSampleFormat(mixFormat, outputFormat) ||
        mixFormat->nChannels == 0 || mixFormat->nSamplesPerSec == 0 ||
        mixFormat->nBlockAlign == 0) {
        CoTaskMemFree(mixFormat);
        CloseHandle(audioEvent);
        AudioDiagnostic(L"unsupported WASAPI mix format");
        return;
    }

    AVChannelLayout inputLayout{};
    if (codec.value->ch_layout.nb_channels > 0) {
        if (av_channel_layout_copy(&inputLayout, &codec.value->ch_layout) < 0) {
            CoTaskMemFree(mixFormat);
            CloseHandle(audioEvent);
            return;
        }
    } else {
        av_channel_layout_default(&inputLayout, 2);
    }
    AVChannelLayout outputLayout{};
    av_channel_layout_default(&outputLayout, mixFormat->nChannels);

    SwrOwner resampler;
    if (swr_alloc_set_opts2(&resampler.value,
        &outputLayout, outputFormat, static_cast<int>(mixFormat->nSamplesPerSec),
        &inputLayout, codec.value->sample_fmt, codec.value->sample_rate,
        0, nullptr) < 0 || !resampler.value || swr_init(resampler.value) < 0) {
        av_channel_layout_uninit(&outputLayout);
        av_channel_layout_uninit(&inputLayout);
        CoTaskMemFree(mixFormat);
        CloseHandle(audioEvent);
        AudioDiagnostic(L"resampler initialization failed");
        return;
    }
    av_channel_layout_uninit(&outputLayout);
    av_channel_layout_uninit(&inputLayout);

    startup.MarkReady(true);
    while (startGate_ && !stopping_.load() && !startGate_->released.load())
        Sleep(2);
    if (stopping_.load()) {
        if (audioEvent) CloseHandle(audioEvent);
        if (mixFormat) CoTaskMemFree(mixFormat);
        return;
    }

    const size_t bytesPerFrame = mixFormat->nBlockAlign;
    const size_t maxQueuedBytes = static_cast<size_t>(mixFormat->nSamplesPerSec) *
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

    AudioDiagnostic(L"audio decode and output started");
    while (!stopping_.load()) {
        if (paused_.load()) {
            if (clientStarted && !clientPaused) {
                audioClient->Stop();
                clientPaused = true;
            }
            WaitForSingleObject(audioEvent, 20);
            continue;
        }
        if (clientPaused) {
            if (FAILED(audioClient->Start())) break;
            clientPaused = false;
        }

        // Decode ahead only until the bounded PCM queue has enough data.
        while (!inputEnded && !stopping_.load() &&
            queuedBytes() < maxQueuedBytes) {
            const int readResult = av_read_frame(format.value, packet.value);
            if (readResult < 0) {
                inputEnded = true;
                break;
            }
            if (packet.value->stream_index == audioIndex) {
                int sendResult = avcodec_send_packet(codec.value, packet.value);
                av_packet_unref(packet.value);
                if (sendResult < 0 && sendResult != AVERROR(EAGAIN)) {
                    inputEnded = true;
                    break;
                }
                while (!stopping_.load()) {
                    const int receiveResult = avcodec_receive_frame(codec.value, frame.value);
                    if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF)
                        break;
                    if (receiveResult < 0 ||
                        !DecodeAndQueue(codec.value, resampler.value, frame.value,
                            mixFormat->nChannels, outputFormat, pending)) {
                        inputEnded = true;
                        break;
                    }
                    av_frame_unref(frame.value);
                    if (queuedBytes() >= maxQueuedBytes) break;
                }
            } else {
                av_packet_unref(packet.value);
            }
        }

        if (inputEnded && !decoderFlushed && !stopping_.load()) {
            avcodec_send_packet(codec.value, nullptr);
            while (!stopping_.load()) {
                const int receiveResult = avcodec_receive_frame(codec.value, frame.value);
                if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF) break;
                if (receiveResult < 0 ||
                    !DecodeAndQueue(codec.value, resampler.value, frame.value,
                        mixFormat->nChannels, outputFormat, pending)) break;
                av_frame_unref(frame.value);
            }
            if (!FlushResampler(resampler.value, mixFormat->nChannels,
                outputFormat, pending)) {
                AudioDiagnostic(L"resampler flush failed");
                break;
            }
            decoderFlushed = true;
        }

        if (!clientStarted &&
            (queuedBytes() >= bytesPerFrame * static_cast<size_t>(mixFormat->nSamplesPerSec / 10) ||
             (inputEnded && queuedBytes() > 0))) {
            if (FAILED(audioClient->Start())) break;
            clientStarted = true;
            clockActive_.store(true);
        }

        if (clientStarted) {
            const DWORD waitResult = WaitForSingleObject(audioEvent, 20);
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
                clockSeconds_.store(startSeconds + static_cast<double>(playedFrames) / mixFormat->nSamplesPerSec);
            }
            if (inputEnded && decoderFlushed && queuedBytes() == 0 && currentPadding == 0)
                break;
        } else if (inputEnded && decoderFlushed && queuedBytes() == 0) {
            break;
        }
    }

    clockActive_.store(false);
    if (clientStarted) audioClient->Stop();
    AudioDiagnostic(stopping_.load() ? L"playback stopped" : L"audio playback finished");
    if (audioEvent) CloseHandle(audioEvent);
    if (mixFormat) CoTaskMemFree(mixFormat);
    } catch (const std::exception&) {
        clockActive_.store(false);
        AudioDiagnostic(L"worker caught a standard C++ exception");
    } catch (...) {
        clockActive_.store(false);
        AudioDiagnostic(L"worker caught an unknown exception");
    }
}
