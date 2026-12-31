#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <commctrl.h>
#include <dwmapi.h>

#include "media_probe.h"
#include "boundary_interval.h"
#include "video_renderer.h"
#include "playback_session.h"
#include "navigation_worker.h"
#include "seek_preview_worker.h"
#include "lossless_export.h"

extern "C"
{
#include <libavutil/log.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
#include <libavutil/hwcontext.h>
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "dwmapi.lib")

namespace
{
    constexpr int kSaveButtonId = 1001;
    constexpr int kPlayButtonId = 1002;
    constexpr int kSeekBarId = 1003;
    constexpr int kSetAButtonId = 1004;
    constexpr int kSetBButtonId = 1005;
    constexpr int kPreviousFrameButtonId = 1006;
    constexpr int kNextFrameButtonId = 1007;
    constexpr int kPreviousKeyframeButtonId = 1008;
    constexpr int kNextKeyframeButtonId = 1009;
    constexpr int kLastFrameButtonId = 1010;
    constexpr int kCloseVideoButtonId = 1011;
    constexpr UINT kLicenseInfoCommand = 0x1FF0;
    constexpr UINT_PTR kUiTimerId = 1;
    constexpr UINT_PTR kNavigationRepeatTimerId = 2;
    constexpr UINT_PTR kSeekPreviewTimerId = 3;
    constexpr UINT_PTR kSeekPreviewIdleTimerId = 5;
    constexpr UINT kSeekPreviewIdleTimeoutMs = 5000;
    constexpr UINT_PTR kPlaybackStartupTimerId = 4;
    constexpr UINT kNavigationRepeatInitialDelayMs = 420;
    constexpr UINT kNavigationRepeatIntervalMs = 140;
    constexpr int kSeekRange = 10000000;
    constexpr UINT kProbeCompletedMessage = WM_APP + 1;
    constexpr UINT kPlaybackFrameMessage = WM_APP + 2;
    constexpr UINT kPlaybackEndedMessage = WM_APP + 3;
    constexpr UINT kNavigationCompletedMessage = WM_APP + 5;
    constexpr UINT kSeekPreviewFrameMessage = WM_APP + 6;
    constexpr UINT kSaveCompletedMessage = WM_APP + 7;
    constexpr wchar_t kWindowClass[] = L"MP4LosslessCutMainWindow";
    constexpr wchar_t kVideoWindowClass[] = L"MP4LosslessCutVideoWindow";

    struct ProbeResult
    {
        bool success = false;
        std::wstring error;
        VideoFrame firstFrame;
        double durationSeconds = 0.0;
    };

    struct SaveWorkerResult { LosslessExportResult result; };

    HWND g_videoWindow = nullptr;
    VideoRenderer g_videoRenderer;
    HWND g_statusLabel = nullptr;
    HWND g_saveButton = nullptr;
    HWND g_playButton = nullptr;
    HWND g_seekBar = nullptr;
    HWND g_timeLabel = nullptr;
    HWND g_boundaryLabel = nullptr;
    HWND g_setAButton = nullptr;
    HWND g_setBButton = nullptr;
    HWND g_previousFrameButton = nullptr;
    HWND g_nextFrameButton = nullptr;
    HWND g_previousKeyframeButton = nullptr;
    HWND g_nextKeyframeButton = nullptr;
    HWND g_lastFrameButton = nullptr;
    HWND g_closeVideoButton = nullptr;
    HFONT g_playButtonFont = nullptr;
    HFONT g_keyframeButtonFont = nullptr;
    double g_durationSeconds = 0.0;
    std::int64_t g_lastDisplayedWhole = -1;
    std::int64_t g_lastDisplayedTotal = -1;
    bool g_videoLoaded = false;
    BoundaryPoint g_boundaryA;
    BoundaryPoint g_boundaryB;
    BoundaryPoint g_displayedFramePoint;
    bool g_seekDragging = false;
    bool g_seekCommitHandled = false;
    SeekPreviewWorker g_seekPreviewWorker;
    std::shared_ptr<AVFrame> g_seekPreviewDisplayedFrame;
    bool g_seekPreviewActive = false;
    bool g_seekPreviewPendingCommit = false;
    bool g_seekResumePlayback = false;
    bool g_seekWasPaused = false;
    double g_seekPreviewRequestedSeconds = 0.0;
    double g_seekOriginalSeconds = 0.0;
    std::uint64_t g_seekPreviewSerial = 0;
    std::uint64_t g_seekPreviewDisplayedSerial = 0;
    int g_lastSeekPreviewRequestedPosition = -1;
    int g_lastTimelinePlayheadPixel = -1;
    PlaybackSession g_playbackSession;
    PlaybackStartGate g_playbackStartGate;
    bool g_playbackStarting = false;
    bool g_playbackActive = false;
    bool g_playbackPaused = false;
    std::wstring g_sourcePath;
    LosslessSourceIdentity g_sourceIdentity;
    void SetStatusMessage(const wchar_t* message)
    {
        if (!g_statusLabel) return;
        if (!message || !*message) {
            SetWindowTextW(g_statusLabel, L"");
            ShowWindow(g_statusLabel, SW_HIDE);
            return;
        }
        SetWindowTextW(g_statusLabel, message);
        ShowWindow(g_statusLabel, SW_SHOW);
    }
    HBRUSH g_backgroundBrush = nullptr;
    HWND g_repeatButton = nullptr;
    NavigationKind g_repeatKind = NavigationKind::NextFrame;
    bool g_repeatHeld = false;
    bool g_suppressNavigationClick = false;

    std::thread g_probeThread;
    std::atomic_bool g_cancelProbe{ false };
    std::mutex g_probeMutex;
    std::unique_ptr<ProbeResult> g_probeResult;
    bool g_isLoading = false;
    bool g_isSaving = false;
    std::thread g_saveThread;
    std::atomic_bool g_cancelSave{ false };

    NavigationWorker g_navigationWorker;
    std::shared_ptr<AVFrame> g_navigationDisplayedFrame;
    bool g_navigationActive = false;
    std::uint64_t g_navigationGeneration = 0;

    void WriteDiagnostic(const wchar_t* message)
    {
        wchar_t tempPath[MAX_PATH]{};
        const DWORD length = GetTempPathW(MAX_PATH, tempPath);
        if (length == 0 || length >= MAX_PATH)
            return;
        std::wstring path = tempPath;
        path += L"MP4LosslessCut-diagnostic.log";
        HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return;
        SYSTEMTIME now{};
        GetLocalTime(&now);
        wchar_t line[1024]{};
        const int count = swprintf_s(line, _countof(line),
            L"%04u-%02u-%02u %02u:%02u:%02u  %s\r\n",
            now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
            now.wSecond, message ? message : L"(null)");
        if (count > 0) {
            DWORD written = 0;
            WriteFile(file, line, static_cast<DWORD>(count * sizeof(wchar_t)), &written, nullptr);
        }
        CloseHandle(file);
    }

    LONG WINAPI DiagnosticExceptionFilter(EXCEPTION_POINTERS* info)
    {
        wchar_t message[256]{};
        const DWORD code = info && info->ExceptionRecord
            ? info->ExceptionRecord->ExceptionCode : 0;
        const void* address = info && info->ExceptionRecord
            ? info->ExceptionRecord->ExceptionAddress : nullptr;
        swprintf_s(message, _countof(message),
            L"UNHANDLED EXCEPTION code=0x%08lX address=%p", code, address);
        WriteDiagnostic(message);
        return EXCEPTION_EXECUTE_HANDLER;
    }

    bool HasMp4Extension(const std::wstring& path)
    {
        const auto dot = path.find_last_of(L'.');
        const auto slash = path.find_last_of(L"\\/");
        if (dot == std::wstring::npos ||
            (slash != std::wstring::npos && dot < slash))
            return false;

        std::wstring extension = path.substr(dot);
        std::transform(extension.begin(), extension.end(), extension.begin(),
            [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
        return extension == L".mp4";
    }

    std::wstring FileNameOnly(const std::wstring& path)
    {
        const auto slash = path.find_last_of(L"\\/");
        return slash == std::wstring::npos ? path : path.substr(slash + 1);
    }

    double CurrentPlaybackPositionSeconds()
    {
        // While paused or previewing a seek, the audio clock remains active
        // but frozen at its pre-pause position. The displayed video position
        // is authoritative until playback is actively advancing again.
        if (!g_playbackActive || g_playbackPaused || g_seekPreviewActive)
            return g_playbackSession.PositionSeconds();

        const auto* audioActive = g_playbackSession.ClockActiveSource();
        if (audioActive && audioActive->load())
            return g_playbackSession.ClockSource()->load();
        return g_playbackSession.PositionSeconds();
    }

    void ResetTimeLabel()
    {
        g_lastDisplayedWhole = -1;
        g_lastDisplayedTotal = -1;
        if (g_timeLabel)
            SetWindowTextW(g_timeLabel, L"00:00:00 / 00:00:00");
    }

    void UpdateTimeLabel(double seconds)
    {
        if (g_durationSeconds <= 0.0)
            return;

        const auto whole = static_cast<std::int64_t>((std::clamp)(
            seconds, 0.0, g_durationSeconds));
        const auto total = static_cast<std::int64_t>(g_durationSeconds);
        if (whole == g_lastDisplayedWhole && total == g_lastDisplayedTotal)
            return;

        wchar_t timeText[96]{};
        swprintf_s(timeText, _countof(timeText),
            L"%02lld:%02lld:%02lld / %02lld:%02lld:%02lld",
            static_cast<long long>(whole / 3600),
            static_cast<long long>((whole / 60) % 60),
            static_cast<long long>(whole % 60),
            static_cast<long long>(total / 3600),
            static_cast<long long>((total / 60) % 60),
            static_cast<long long>(total % 60));
        SetWindowTextW(g_timeLabel, timeText);
        g_lastDisplayedWhole = whole;
        g_lastDisplayedTotal = total;
    }

    void UpdatePlaybackTimer(HWND window)
    {
        if (g_playbackActive && !g_playbackPaused)
            SetTimer(window, kUiTimerId, 100, nullptr);
        else
            KillTimer(window, kUiTimerId);
    }

    int TimelinePlayheadPixel(HWND control, double seconds)
    {
        RECT client{};
        GetClientRect(control, &client);
        const int left = client.left + 8;
        const int right = client.right - 8;
        const double ratio = g_durationSeconds > 0.0
            ? (std::clamp)(seconds / g_durationSeconds, 0.0, 1.0) : 0.0;
        return left + static_cast<int>(std::llround(ratio * (right - left)));
    }

    void UpdateTimelineUi(double seconds, bool suppressUnchangedPixel = false)
    {
        if (g_durationSeconds <= 0.0)
            return;

        seconds = (std::clamp)(seconds, 0.0, g_durationSeconds);
        SendMessageW(g_seekBar, TBM_SETPOS, FALSE,
            static_cast<LPARAM>(std::llround(
                seconds / g_durationSeconds * kSeekRange)));
        const int playheadPixel = TimelinePlayheadPixel(g_seekBar, seconds);
        if (!suppressUnchangedPixel || playheadPixel != g_lastTimelinePlayheadPixel)
            InvalidateRect(g_seekBar, nullptr, FALSE);
        g_lastTimelinePlayheadPixel = playheadPixel;
        UpdateTimeLabel(seconds);
    }
    std::wstring FormatBoundaryTime(const BoundaryPoint& point)
    {
        if (!point.valid)
            return L"未指定";

        const auto milliseconds = static_cast<std::int64_t>(
            std::llround((std::max)(0.0, point.seconds) * 1000.0));
        const auto hours = milliseconds / 3600000;
        const auto minutes = (milliseconds / 60000) % 60;
        const auto seconds = (milliseconds / 1000) % 60;
        const auto millis = milliseconds % 1000;
        wchar_t buffer[64]{};
        swprintf_s(buffer, _countof(buffer), L"%02lld:%02lld:%02lld.%03lld",
            static_cast<long long>(hours), static_cast<long long>(minutes),
            static_cast<long long>(seconds), static_cast<long long>(millis));
        return buffer;
    }

    void UpdateBoundaryUi()
    {
        if (g_boundaryLabel)
        {
            std::wstring label = L"A: " + FormatBoundaryTime(g_boundaryA) +
                L"    B: " + FormatBoundaryTime(g_boundaryB);
            if (g_boundaryA.valid && g_boundaryB.valid)
            {
                label += IsValidBoundaryInterval(g_boundaryA, g_boundaryB)
                    ? L"    区間有効" : L"    AはBより前に設定してください";
            }
            SetWindowTextW(g_boundaryLabel, label.c_str());
        }

        if (g_seekBar) InvalidateRect(g_seekBar, nullptr, FALSE);
        const bool canSetBoundary =
            g_videoLoaded && !g_isLoading && !g_isSaving && g_displayedFramePoint.valid;
        if (g_setAButton) EnableWindow(g_setAButton, canSetBoundary);
        if (g_setBButton) EnableWindow(g_setBButton, canSetBoundary);
        if (g_seekBar)
            EnableWindow(g_seekBar,
                g_videoLoaded && g_durationSeconds > 0.0 && !g_isSaving);
        const bool canNavigate = g_videoLoaded && !g_isLoading && !g_isSaving;
        if (g_previousFrameButton) EnableWindow(g_previousFrameButton, canNavigate);
        if (g_nextFrameButton) EnableWindow(g_nextFrameButton, canNavigate);
        if (g_previousKeyframeButton) EnableWindow(g_previousKeyframeButton, canNavigate);
        if (g_nextKeyframeButton) EnableWindow(g_nextKeyframeButton, canNavigate);
        if (g_lastFrameButton) EnableWindow(g_lastFrameButton, canNavigate);
        if (g_seekBar && g_navigationActive) EnableWindow(g_seekBar, FALSE);
        if (g_closeVideoButton)
            EnableWindow(g_closeVideoButton, g_videoLoaded && !g_isLoading && !g_isSaving);
        if (g_saveButton)
            EnableWindow(g_saveButton, g_isSaving ||
                (g_videoLoaded && !g_isLoading &&
                IsValidBoundaryInterval(g_boundaryA, g_boundaryB)));
        if (g_playButton) EnableWindow(g_playButton, g_videoLoaded && !g_isSaving && !g_isLoading);
    }

    void ResetMediaState(HWND window)
    {
        g_sourcePath.clear();
        g_sourceIdentity = LosslessSourceIdentity{};
        g_durationSeconds = 0.0;
        g_videoLoaded = false;
        g_boundaryA = BoundaryPoint{};
        g_boundaryB = BoundaryPoint{};
        g_displayedFramePoint = BoundaryPoint{};
        g_playbackSession.SetPositionSeconds(0.0);
        g_videoRenderer.ReleaseFrameResources();
        g_seekPreviewDisplayedFrame.reset();
        g_navigationDisplayedFrame.reset();
        ResetTimeLabel();
        if (window)
            SetWindowTextW(window, L"無劣化 MP4 カット");
        if (g_playButton)
            SetWindowTextW(g_playButton, L"再生");
        UpdateBoundaryUi();
    }

    void CancelNavigation(HWND window = nullptr, bool preserveDisplayedFrame = true)
    {
        ++g_navigationGeneration;
        g_navigationWorker.CancelAndJoin();
        if (preserveDisplayedFrame)
            g_videoRenderer.TrimD3D11ViewCache();
        g_navigationDisplayedFrame.reset();
        if (window) {
            MSG stale{};
            while (PeekMessageW(&stale, window, kNavigationCompletedMessage,
                kNavigationCompletedMessage, PM_REMOVE))
                delete reinterpret_cast<NavigationResult*>(stale.lParam);
        }
        g_navigationActive = false;
    }

    void DiscardQueuedPlaybackMessages(HWND window)
    {
        if (!window) return;
        MSG stale{};
        // The frame notification carries no owning pointer. The pending view
        // remains inside VideoPlayback and is valid only until Stop() completes.
        while (PeekMessageW(&stale, window, kPlaybackFrameMessage,
            kPlaybackFrameMessage, PM_REMOVE)) {}
        while (PeekMessageW(&stale, window, kPlaybackEndedMessage,
            kPlaybackEndedMessage, PM_REMOVE)) {}
    }

    void CancelPlaybackStartup(HWND window);
    void StopSeekPreview(HWND window, bool preserveDisplayedFrame = true);
    void StopNavigationRepeat(HWND window, bool preserveDisplayedFrame = true);

    void StartNavigation(HWND window, NavigationKind kind)
    {
        if (!g_videoLoaded || g_isLoading || g_sourcePath.empty())
            return;

        // Keep the demuxer and decoder open across successful requests in
        // one held navigation gesture. All other operations cancel the session.
        const bool reuseSession = g_navigationWorker.HasSession();
        const double currentSeconds = (std::clamp)(
            g_playbackSession.PositionSeconds(), 0.0, g_durationSeconds);
        if (!reuseSession) {
            CancelNavigation(window);
            StopSeekPreview(window);
            CancelPlaybackStartup(window);
            g_playbackSession.Stop();
            DiscardQueuedPlaybackMessages(window);

            g_playbackActive = false;
            g_playbackPaused = false;
            UpdatePlaybackTimer(window);
            SetWindowTextW(g_playButton, L"再生");
        }
        std::wstring error;
        g_navigationActive = true;
        if (!g_navigationWorker.Start(g_sourcePath, currentSeconds, kind,
            window, kNavigationCompletedMessage, g_navigationGeneration,
            &g_videoRenderer, error)) {
            g_navigationActive = false;
            StopNavigationRepeat(window);
            SetStatusMessage(error.c_str());
            UpdateBoundaryUi();
            return;
        }
        UpdateBoundaryUi();
    }

    void HandleNavigationCompleted(NavigationResult* result)
    {
        std::unique_ptr<NavigationResult> owned(result);
        if (!owned)
            return;
        struct ResultAckGuard {
            NavigationWorker& worker;
            std::uint64_t requestId;
            ~ResultAckGuard() { worker.AcknowledgeResult(requestId); }
        } ack{ g_navigationWorker, owned->requestId };
        if (owned->generation != g_navigationGeneration)
            return;
        g_navigationActive = false;

        if (!owned->success) {
            StopNavigationRepeat(GetParent(g_playButton));
            if (owned->internalError) {
                SetStatusMessage(L"フレーム移動中に予期しないエラーが発生しました。");
            } else if (!owned->error.empty() &&
                owned->error != L"フレーム移動はキャンセルされました。") {
                SetStatusMessage(owned->error.c_str());
            }
            UpdateBoundaryUi();
            return;
        }

        std::wstring renderError;
        bool rendered = false;
        if (owned->avFrame) {
            const AVFrame* decoded = owned->avFrame.get();
            const auto format = static_cast<AVPixelFormat>(decoded->format);
            if (format == AV_PIX_FMT_D3D11) {
                const auto* frames = decoded->hw_frames_ctx
                    ? reinterpret_cast<const AVHWFramesContext*>(decoded->hw_frames_ctx->data)
                    : nullptr;
                if (decoded->data[0] && frames &&
                    frames->sw_format == AV_PIX_FMT_NV12 &&
                    IsSupportedFrameSize(decoded->width, decoded->height) &&
                    !(decoded->width & 1) && !(decoded->height & 1)) {
                    rendered = g_videoRenderer.SetD3D11Frame(
                        reinterpret_cast<ID3D11Texture2D*>(decoded->data[0]),
                        static_cast<UINT>(reinterpret_cast<std::uintptr_t>(decoded->data[1])),
                        decoded->width, decoded->height,
                        owned->frame.fullRange, owned->frame.bt709, renderError);
                    if (rendered && g_repeatHeld)
                        g_navigationDisplayedFrame = std::move(owned->avFrame);
                } else {
                    renderError = L"D3D11ナビゲーション映像の形式が不正です。";
                }
            } else if (format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUVJ420P) {
                const int chromaWidth = (decoded->width + 1) / 2;
                if (IsSupportedFrameSize(decoded->width, decoded->height) &&
                    decoded->data[0] && decoded->data[1] && decoded->data[2] &&
                    decoded->linesize[0] >= decoded->width &&
                    decoded->linesize[1] >= chromaWidth &&
                    decoded->linesize[2] >= chromaWidth) {
                    VideoFrameView view{};
                    view.width = owned->frame.width;
                    view.height = owned->frame.height;
                    view.fullRange = owned->frame.fullRange;
                    view.bt709 = owned->frame.bt709;
                    view.timestampValid = owned->frame.timestampValid;
                    view.pts = owned->frame.pts;
                    view.timeBaseNum = owned->frame.timeBaseNum;
                    view.timeBaseDen = owned->frame.timeBaseDen;
                    view.seconds = owned->frame.seconds;
                    view.planes[0] = decoded->data[0];
                    view.planes[1] = decoded->data[1];
                    view.planes[2] = decoded->data[2];
                    view.strides[0] = decoded->linesize[0];
                    view.strides[1] = decoded->linesize[1];
                    view.strides[2] = decoded->linesize[2];
                    rendered = g_videoRenderer.SetFrame(view, renderError);
                    if (rendered)
                        g_navigationDisplayedFrame.reset();
                } else {
                    renderError = L"CPUナビゲーション映像の形式が不正です。";
                }
            } else {
                renderError = L"ナビゲーション映像の形式が対応していません。";
            }
        } else {
            renderError = L"ナビゲーション映像フレームを保持できませんでした。";
        }
        if (!rendered) {
            StopNavigationRepeat(GetParent(g_playButton));
            SetStatusMessage(renderError.c_str());
            UpdateBoundaryUi();
            return;
        }
        if (!g_repeatHeld) {
            g_navigationWorker.CancelAndJoin();
            g_videoRenderer.TrimD3D11ViewCache();
            g_navigationDisplayedFrame.reset();
            owned->avFrame.reset();
        }
        g_playbackSession.SetPositionSeconds(owned->seconds);
        g_displayedFramePoint = BoundaryPoint{};
        if (owned->frame.timestampValid) {
            g_displayedFramePoint.valid = true;
            g_displayedFramePoint.pts = owned->frame.pts;
            g_displayedFramePoint.timeBase = AVRational{ owned->frame.timeBaseNum, owned->frame.timeBaseDen };
            g_displayedFramePoint.seconds = owned->frame.seconds;
        }
        SetStatusMessage(L"");
        UpdateTimelineUi(owned->seconds);
        UpdateBoundaryUi();
    }

    void SetBoundaryFromDisplayedFrame(bool isStartBoundary)
    {
        if (!g_videoLoaded || g_isLoading || g_isSaving || !g_displayedFramePoint.valid)
            return;
        if (isStartBoundary)
            g_boundaryA = g_displayedFramePoint;
        else
            g_boundaryB = g_displayedFramePoint;
        UpdateBoundaryUi();
        if (g_boundaryA.valid && g_boundaryB.valid) {
            if (!IsValidBoundaryInterval(g_boundaryA, g_boundaryB))
                SetStatusMessage(L"A地点はB地点より前に設定してください。");
            else
                SetStatusMessage(L"");
        }
    }

    void UpdateLayout(HWND window)
    {
        RECT client{};
        GetClientRect(window, &client);
        const int width = client.right - client.left;
        const int height = client.bottom - client.top;
        constexpr int margin = 12;
        constexpr int videoTop = 20;
        constexpr int minimumVideoHeight = 120;
        const int contentWidth = std::max(100, width - margin * 2);

        const int seekTop = std::max(videoTop + minimumVideoHeight + 10, height - 178);
        const int videoHeight = seekTop - videoTop - 10;
        if (g_videoWindow)
            MoveWindow(g_videoWindow, margin, videoTop, contentWidth, videoHeight, TRUE);
        if (g_seekBar) MoveWindow(g_seekBar, margin, seekTop, contentWidth, 32, TRUE);
        const int timeTop = seekTop + 35;
        const int boundaryTop = timeTop + 23;
        const int buttonY = boundaryTop + 32;
        if (g_timeLabel) MoveWindow(g_timeLabel, margin, timeTop, contentWidth, 22, TRUE);
        if (g_boundaryLabel) MoveWindow(g_boundaryLabel, margin, boundaryTop, contentWidth, 22, TRUE);

        const int widths[] = { 78, 78, 92, 92, 54, 76, 54, 78, 86, 86 };
        constexpr int buttonCount = static_cast<int>(_countof(widths));
        constexpr int gap = 4;
        constexpr int keyframeOuterGap = 4;
        int totalWidth = gap * (buttonCount - 1) + keyframeOuterGap * 2;
        for (int buttonWidth : widths) totalWidth += buttonWidth;
        int x = margin + (contentWidth - totalWidth) / 2;
        constexpr int buttonHeight = 30;
        const auto place = [&](HWND button, int buttonWidth,
            bool prominent = false, bool keyframe = false) {
            if (button) {
                const int y = prominent ? buttonY - 3 : (keyframe ? buttonY - 1 : buttonY);
                const int h = prominent ? buttonHeight + 6 : (keyframe ? buttonHeight + 2 : buttonHeight);
                MoveWindow(button, x, y, buttonWidth, h, TRUE);
            }
            x += buttonWidth + gap;
        };
        place(g_previousFrameButton, widths[0]);
        place(g_nextFrameButton, widths[1]);
        x += keyframeOuterGap;
        place(g_previousKeyframeButton, widths[2], false, true);
        place(g_nextKeyframeButton, widths[3], false, true);
        x += keyframeOuterGap;
        place(g_setAButton, widths[4]);
        place(g_playButton, widths[5], true);
        place(g_setBButton, widths[6]);
        place(g_lastFrameButton, widths[7]);
        place(g_closeVideoButton, widths[8]);
        place(g_saveButton, widths[9]);
        if (g_statusLabel) MoveWindow(g_statusLabel, margin, buttonY + 40, contentWidth, 24, TRUE);
    }

    void StartLosslessSave(HWND window, const std::wstring& outputPath)
    {
        if (g_isSaving || g_sourcePath.empty() || !g_videoLoaded ||
            !IsValidBoundaryInterval(g_boundaryA, g_boundaryB)) return;
        StopSeekPreview(window);
        CancelNavigation(window);
        CancelPlaybackStartup(window);
        g_playbackSession.Stop();
        g_videoRenderer.TrimD3D11ViewCache();
        DiscardQueuedPlaybackMessages(window);
        g_playbackActive = false;
        g_playbackPaused = false;
        UpdatePlaybackTimer(window);
        SetWindowTextW(g_playButton, L"再生");
        g_isSaving = true;
        g_seekDragging = false;
        g_cancelSave.store(false);
        DragAcceptFiles(window, FALSE);
        SetWindowTextW(g_saveButton, L"キャンセル");
        UpdateBoundaryUi();
        const std::wstring inputPath = g_sourcePath;
        const BoundaryPoint startPoint = g_boundaryA;
        const BoundaryPoint endPoint = g_boundaryB;
        const LosslessSourceIdentity sourceIdentity = g_sourceIdentity;
        try {
            g_saveThread = std::thread([window, inputPath, outputPath, startPoint, endPoint, sourceIdentity]() {
                auto* completed = new SaveWorkerResult();
                try {
                    completed->result = SaveMp4Lossless(inputPath, outputPath,
                        startPoint, endPoint, sourceIdentity, g_cancelSave);
                } catch (...) {
                    completed->result.error = L"保存中に予期しない内部エラーが発生しました。";
                }
                if (!PostMessageW(window, kSaveCompletedMessage, 0,
                    reinterpret_cast<LPARAM>(completed))) delete completed;
            });
        } catch (...) {
            g_isSaving = false;
            DragAcceptFiles(window, TRUE);
            SetWindowTextW(g_saveButton, L"保存");
            SetStatusMessage(L"保存処理を開始できませんでした。");
            UpdateBoundaryUi();
        }
    }

    void SelectOutputPath(HWND window)
    {
        if (g_sourcePath.empty() || g_isLoading || g_isSaving || !g_videoLoaded ||
            !IsValidBoundaryInterval(g_boundaryA, g_boundaryB)) return;
        std::wstring baseName = FileNameOnly(g_sourcePath);
        const auto dot = baseName.find_last_of(L'.');
        if (dot != std::wstring::npos) baseName.resize(dot);
        baseName += L"_cut.mp4";
        std::vector<wchar_t> fileBuffer(32768, L'\0');
        wcsncpy_s(fileBuffer.data(), fileBuffer.size(), baseName.c_str(), _TRUNCATE);
        const wchar_t filter[] = L"MP4 ファイル (*.mp4)\0*.mp4\0\0";
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = window;
        dialog.lpstrFilter = filter;
        dialog.lpstrFile = fileBuffer.data();
        dialog.nMaxFile = static_cast<DWORD>(fileBuffer.size());
        dialog.lpstrDefExt = L"mp4";
        dialog.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        dialog.lpstrTitle = L"保存先を指定（既存ファイルは上書きしません）";
        if (GetSaveFileNameW(&dialog)) {
            const std::wstring selected = fileBuffer.data();
            if (GetFileAttributesW(selected.c_str()) != INVALID_FILE_ATTRIBUTES) {
                SetStatusMessage(L"同名のファイルが既に存在します。別の名前を指定してください。");
                return;
            }
            StartLosslessSave(window, selected);
        }
    }

    void HandleSaveCompleted(HWND window, SaveWorkerResult* completed)
    {
        std::unique_ptr<SaveWorkerResult> owned(completed);
        if (g_saveThread.joinable()) g_saveThread.join();
        g_isSaving = false;
        g_cancelSave.store(false);
        DragAcceptFiles(window, TRUE);
        SetWindowTextW(g_saveButton, L"保存");
        if (owned && owned->result.success) {
            SetStatusMessage(L"");
            g_boundaryA = BoundaryPoint{};
            g_boundaryB = BoundaryPoint{};
        } else if (owned) {
            SetStatusMessage(owned->result.error.empty()
                ? L"保存に失敗しました。" : owned->result.error.c_str());
        } else {
            SetStatusMessage(L"保存結果を受け取れませんでした。");
        }
        UpdateBoundaryUi();
    }

    void CancelPlaybackStartup(HWND window)
    {
        KillTimer(window, kPlaybackStartupTimerId);
        g_playbackStarting = false;
        g_playbackStartGate.Release();
    }

    bool StartPlaybackWorkers(HWND window, double startSeconds, std::wstring& error)
    {
        // Join any previous workers before resetting their shared startup gate.
        CancelPlaybackStartup(window);
        g_playbackSession.Stop();
        DiscardQueuedPlaybackMessages(window);
        g_videoRenderer.TrimD3D11ViewCache();
        g_playbackStartGate.Reset();
        g_playbackSession.SetPositionSeconds(startSeconds);
        if (!g_playbackSession.Start(g_sourcePath, window, kPlaybackFrameMessage,
            startSeconds, g_playbackStartGate, &g_videoRenderer, error)) {
            g_playbackStartGate.Release();
            return false;
        }
        g_playbackStarting = true;
        SetTimer(window, kPlaybackStartupTimerId, 10, nullptr);
        return true;
    }

    void HandlePlaybackStartup(HWND window)
    {
        if (!g_playbackStarting) return;
        if (g_playbackStartGate.videoFailed.load()) {
            CancelPlaybackStartup(window);
            g_playbackSession.Stop();
            DiscardQueuedPlaybackMessages(window);
            g_playbackActive = false;
            g_playbackPaused = false;
            UpdatePlaybackTimer(window);
            SetWindowTextW(g_playButton, L"再生");
            SetStatusMessage(L"映像の再生準備ができませんでした。");
            UpdateBoundaryUi();
            return;
        }
        if (g_playbackStartGate.videoReady.load() &&
            g_playbackStartGate.audioReady.load()) {
            g_playbackStartGate.Release();
            KillTimer(window, kPlaybackStartupTimerId);
            g_playbackStarting = false;
            SetStatusMessage(L"");
        }
    }

    void StopSeekPreview(HWND window, bool preserveDisplayedFrame)
    {
        KillTimer(window, kSeekPreviewTimerId);
        KillTimer(window, kSeekPreviewIdleTimerId);
        if (g_seekPreviewActive)
            g_seekPreviewWorker.Stop();
        g_seekPreviewActive = false;
        g_seekPreviewPendingCommit = false;
        MSG stale{};
        while (PeekMessageW(&stale, window, kSeekPreviewFrameMessage,
            kSeekPreviewFrameMessage, PM_REMOVE))
            delete reinterpret_cast<SeekPreviewResult*>(stale.lParam);
        if (g_seekPreviewDisplayedFrame) {
            if (preserveDisplayedFrame)
                g_videoRenderer.TrimD3D11ViewCache();
            g_seekPreviewDisplayedFrame.reset();
        }
        g_lastSeekPreviewRequestedPosition = -1;
    }

    void CloseLoadedVideo(HWND window)
    {
        if (!g_videoLoaded || g_isLoading || g_isSaving)
            return;

        StopNavigationRepeat(window, false);
        StopSeekPreview(window, false);
        CancelNavigation(window, false);
        CancelPlaybackStartup(window);
        g_playbackSession.Stop();
        DiscardQueuedPlaybackMessages(window);

        g_playbackActive = false;
        g_playbackPaused = false;
        g_seekDragging = false;
        g_seekCommitHandled = false;
        UpdatePlaybackTimer(window);
        SetWindowTextW(g_playButton, L"再生");
        SetStatusMessage(L"");
        ResetMediaState(window);
        UpdateBoundaryUi();
    }

    bool RestoreSeekPlayback(HWND window)
    {
        g_playbackSession.SetPositionSeconds(g_seekOriginalSeconds);
        if (g_seekResumePlayback) {
            std::wstring error;
            if (!StartPlaybackWorkers(window, g_seekOriginalSeconds, error)) {
                g_playbackActive = false;
                g_playbackPaused = false;
                SetWindowTextW(g_playButton, L"再生");
                if (!error.empty()) SetStatusMessage(error.c_str());
                UpdatePlaybackTimer(window);
                return false;
            }
            g_playbackActive = true;
            g_playbackPaused = false;
            SetWindowTextW(g_playButton, L"一時停止");
        } else {
            g_playbackActive = false;
            g_playbackPaused = false;
            SetWindowTextW(g_playButton, g_seekWasPaused ? L"再開" : L"再生");
        }
        UpdatePlaybackTimer(window);
        UpdateTimelineUi(g_seekOriginalSeconds);
        UpdateBoundaryUi();
        return true;
    }

    bool StartSeekPreview(HWND window)
    {
        if (g_seekPreviewActive) return true;
        if (!g_videoLoaded || g_sourcePath.empty()) return false;
        KillTimer(window, kSeekPreviewIdleTimerId);
        g_seekOriginalSeconds = (std::clamp)(g_playbackSession.PositionSeconds(),
            0.0, g_durationSeconds);
        g_seekResumePlayback = g_playbackActive && !g_playbackPaused;
        g_seekWasPaused = g_playbackActive && g_playbackPaused;
        g_seekPreviewPendingCommit = false;
        CancelNavigation(window);
        CancelPlaybackStartup(window);
        g_playbackSession.Stop();
        g_videoRenderer.TrimD3D11ViewCache();
        DiscardQueuedPlaybackMessages(window);
        g_playbackActive = false;
        g_playbackPaused = false;
        UpdatePlaybackTimer(window);

        std::wstring error;
        if (!g_seekPreviewWorker.Start(g_sourcePath, window,
            kSeekPreviewFrameMessage, &g_videoRenderer, error)) {
            RestoreSeekPlayback(window);
            SetStatusMessage(error.empty()
                ? L"シークプレビューを開始できませんでした。" : error.c_str());
            return false;
        }
        g_seekPreviewActive = true;
        g_seekPreviewSerial = 0;
        g_seekPreviewDisplayedSerial = 0;
        g_lastSeekPreviewRequestedPosition = -1;
        SetTimer(window, kSeekPreviewTimerId, 80, nullptr);
        return true;
    }

    void RequestSeekPreviewAtCurrentPosition(
        bool interruptActive = false, bool timerRequest = false)
    {
        if (!g_seekPreviewActive || !g_seekBar || g_durationSeconds <= 0.0)
            return;
        const int trackbarPosition = static_cast<int>(
            SendMessageW(g_seekBar, TBM_GETPOS, 0, 0));
        if (timerRequest && !interruptActive &&
            trackbarPosition == g_lastSeekPreviewRequestedPosition)
            return;
        g_lastSeekPreviewRequestedPosition = trackbarPosition;
        g_seekPreviewRequestedSeconds = g_durationSeconds *
            static_cast<double>(trackbarPosition) / kSeekRange;
        const std::uint64_t serial = ++g_seekPreviewSerial;
        g_seekPreviewWorker.Request(g_seekPreviewRequestedSeconds, serial, interruptActive);
        InvalidateRect(g_seekBar, nullptr, FALSE);
    }

    void HandleSeekPreviewFrame(SeekPreviewResult* result)
    {
        std::unique_ptr<SeekPreviewResult> owned(result);
        if (!owned) return;
        struct PresentationAck
        {
            SeekPreviewWorker* worker = nullptr;
            bool pending = false;
            std::uint64_t serial = 0;
            void Send()
            {
                if (pending && worker) {
                    pending = false;
                    worker->AcknowledgeFrame(serial);
                }
            }
            ~PresentationAck() { Send(); }
        } presentationAck{ &g_seekPreviewWorker,
            static_cast<bool>(owned->gpuFrame) || static_cast<bool>(owned->cpuFrame), owned->serial };
        if (!owned->success) {
            if (!g_seekPreviewActive || !g_videoLoaded ||
                (!owned->workerFailed && owned->serial != 0 &&
                    owned->serial != g_seekPreviewSerial))
                return;
            StopSeekPreview(GetParent(g_seekBar));
            g_seekDragging = false;
            RestoreSeekPlayback(GetParent(g_seekBar));
            SetStatusMessage(L"シークプレビューに失敗しました。");
            UpdateBoundaryUi();
            return;
        }
        if ((!g_seekDragging && !g_seekPreviewPendingCommit) ||
            !g_seekPreviewActive || !g_videoLoaded) return;

        // While dragging, show completed intermediate frames instead of
        // discarding every result merely because the thumb moved again.
        // Results are produced by one worker in request order, so the
        // displayed serial prevents an older queued frame from replacing
        // a newer one. A released drag still requires the exact final serial.
        if (g_seekPreviewPendingCommit) {
            if (owned->serial != g_seekPreviewSerial)
                return;
        } else {
            if (!g_seekDragging || owned->serial <= g_seekPreviewDisplayedSerial)
                return;
        }
        g_seekPreviewDisplayedSerial = owned->serial;

        std::wstring renderError;
        bool rendered = false;
        if (owned->gpuFrame) {
            AVFrame* gpu = owned->gpuFrame.get();
            if (gpu->format == AV_PIX_FMT_D3D11 && gpu->data[0]) {
                rendered = g_videoRenderer.SetD3D11Frame(
                    reinterpret_cast<ID3D11Texture2D*>(gpu->data[0]),
                    static_cast<UINT>(reinterpret_cast<std::uintptr_t>(gpu->data[1])),
                    owned->frame.width, owned->frame.height,
                    owned->frame.fullRange, owned->frame.bt709, renderError);
            } else {
                renderError = L"D3D11プレビュー映像の形式が不正です。";
            }
            if (rendered)
                g_seekPreviewDisplayedFrame = std::move(owned->gpuFrame);
        } else if (owned->cpuFrame) {
            const AVFrame* cpu = owned->cpuFrame.get();
            const auto format = static_cast<AVPixelFormat>(cpu->format);
            if ((format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUVJ420P) &&
                IsSupportedFrameSize(cpu->width, cpu->height) &&
                cpu->data[0] && cpu->data[1] && cpu->data[2] &&
                cpu->linesize[0] >= cpu->width &&
                cpu->linesize[1] >= (cpu->width + 1) / 2 &&
                cpu->linesize[2] >= (cpu->width + 1) / 2) {
                VideoFrameView view{};
                view.width = cpu->width;
                view.height = cpu->height;
                view.fullRange = owned->frame.fullRange;
                view.bt709 = owned->frame.bt709;
                view.timestampValid = owned->frame.timestampValid;
                view.pts = owned->frame.pts;
                view.timeBaseNum = owned->frame.timeBaseNum;
                view.timeBaseDen = owned->frame.timeBaseDen;
                view.seconds = owned->frame.seconds;
                view.planes[0] = cpu->data[0];
                view.planes[1] = cpu->data[1];
                view.planes[2] = cpu->data[2];
                view.strides[0] = cpu->linesize[0];
                view.strides[1] = cpu->linesize[1];
                view.strides[2] = cpu->linesize[2];
                rendered = g_videoRenderer.SetFrame(view, renderError);
            } else {
                renderError = L"CPUプレビュー映像の形式が不正です。";
            }
            if (rendered)
                g_seekPreviewDisplayedFrame.reset();
        } else {
            rendered = g_videoRenderer.SetFrame(owned->frame, renderError);
            if (rendered)
                g_seekPreviewDisplayedFrame.reset();
        }
        if (!rendered) {
            if (g_seekDragging && !g_seekPreviewPendingCommit)
                g_lastSeekPreviewRequestedPosition = -1;
            WriteDiagnostic(L"Seek preview: renderer rejected decoded frame");
            SetStatusMessage(renderError.c_str());
            return;
        }
        // Release the worker before commit handling can stop the preview from
        // inside this UI callback.
        presentationAck.Send();

        g_playbackSession.SetPositionSeconds(owned->seconds);
        g_displayedFramePoint = BoundaryPoint{};
        if (owned->frame.timestampValid) {
            g_displayedFramePoint.valid = true;
            g_displayedFramePoint.pts = owned->frame.pts;
            g_displayedFramePoint.timeBase = AVRational{ owned->frame.timeBaseNum, owned->frame.timeBaseDen };
            g_displayedFramePoint.seconds = owned->frame.seconds;
        }
        UpdateTimeLabel(owned->seconds);

        if (!g_seekPreviewPendingCommit)
            return;

        SetStatusMessage(L"");
        const bool resumePlayback = g_seekResumePlayback;
        const bool wasPaused = g_seekWasPaused;
        g_seekPreviewPendingCommit = false;
        if (g_durationSeconds > 0.0) {
            const double ratio = (std::clamp)(
                owned->seconds / g_durationSeconds, 0.0, 1.0);
            SendMessageW(g_seekBar, TBM_SETPOS, TRUE,
                static_cast<LPARAM>(std::llround(ratio * kSeekRange)));
        }
        // Keep the preview worker and its FFmpeg decoder open while paused.
        // Subsequent clicks can reuse them instead of reopening the file.
        g_playbackActive = false;
        g_playbackPaused = false;

        if (resumePlayback) {
            // The preview decoder is no longer needed once playback resumes.
            StopSeekPreview(GetParent(g_seekBar));
            // SetFrame has uploaded the preview pixels to D3D11; release the
            // temporary CPU-side YUV buffers before starting playback workers.
            owned->frame = VideoFrame{};
            owned->cpuFrame.reset();

            std::wstring startError;
            if (StartPlaybackWorkers(GetParent(g_seekBar), owned->seconds, startError)) {
                g_playbackActive = true;
                SetWindowTextW(g_playButton, L"一時停止");
            } else {
                CancelPlaybackStartup(GetParent(g_seekBar));
                g_playbackSession.Stop();
                DiscardQueuedPlaybackMessages(GetParent(g_seekBar));
                SetWindowTextW(g_playButton, L"再生");
                SetStatusMessage(startError.c_str());
            }
        } else {
            SetWindowTextW(g_playButton, wasPaused ? L"再開" : L"再生");
            HWND window = GetParent(g_seekBar);
            KillTimer(window, kSeekPreviewTimerId);
            if (!SetTimer(window, kSeekPreviewIdleTimerId,
                kSeekPreviewIdleTimeoutMs, nullptr))
                StopSeekPreview(window);
        }
        UpdatePlaybackTimer(GetParent(g_seekBar));
        UpdateBoundaryUi();
    }

    void StartProbe(HWND window, const std::wstring& path)
    {
        g_boundaryA = BoundaryPoint{};
        g_boundaryB = BoundaryPoint{};
        g_displayedFramePoint = BoundaryPoint{};
        g_seekDragging = false;
        if (g_probeThread.joinable())
            g_probeThread.join();

        g_cancelProbe.store(false);
        g_isLoading = true;
        g_videoLoaded = false;
        UpdateBoundaryUi();
        DragAcceptFiles(window, FALSE);
        EnableWindow(g_saveButton, FALSE);
        SetWindowTextW(window,
            (L"無劣化 MP4 カット - " + FileNameOnly(path)).c_str());

        try {
            g_probeThread = std::thread([window, path]()
            {
                std::unique_ptr<ProbeResult> result;
                try {
                    result = std::make_unique<ProbeResult>();
                    result->success = ProbeMp4File(
                        path, g_cancelProbe, result->error, &g_videoRenderer,
                        result->firstFrame, result->durationSeconds);
                }
                catch (const std::exception&) {
                    if (result) {
                        result->success = false;
                        result->error = L"解析中にメモリ確保または内部処理の例外が発生しました。診断ログを確認してください。";
                    }
                    WriteDiagnostic(L"Probe worker caught std::exception");
                }
                catch (...) {
                    if (result) {
                        result->success = false;
                        result->error = L"解析中に予期しない内部例外が発生しました。診断ログを確認してください。";
                    }
                    WriteDiagnostic(L"Probe worker caught unknown C++ exception");
                }
                if (!result || !result->success)
                    WriteDiagnostic(L"Probe worker completed with error");

                {
                    std::lock_guard<std::mutex> lock(g_probeMutex);
                    g_probeResult = std::move(result);
                }

                PostMessageW(window, kProbeCompletedMessage, 0, 0);
            });
        }
        catch (...) {
            g_isLoading = false;
            DragAcceptFiles(window, TRUE);
            ResetMediaState(window);
            SetStatusMessage(L"解析処理を開始できませんでした。");
        }
    }

    void HandleProbeCompleted(HWND window)
    {
        if (g_probeThread.joinable()) {
            g_probeThread.join();
            }

        g_isLoading = false;
        DragAcceptFiles(window, TRUE);

        std::unique_ptr<ProbeResult> result;
        {
            std::lock_guard<std::mutex> lock(g_probeMutex);
            result = std::move(g_probeResult);
        }

        if (!result) {
            ResetMediaState(window);
            SetStatusMessage(L"解析結果を受け取れませんでした。");
            return;
        }

        if (result->success)
        {
            std::wstring renderError;
            bool rendered = false;
            const AVFrame* decoded = result->firstFrame.decodedFrame.get();
            if (decoded && decoded->format == AV_PIX_FMT_D3D11 && decoded->data[0]) {
                const auto* frames = decoded->hw_frames_ctx
                    ? reinterpret_cast<const AVHWFramesContext*>(decoded->hw_frames_ctx->data)
                    : nullptr;
                if (frames && frames->sw_format == AV_PIX_FMT_NV12 &&
                    IsSupportedFrameSize(decoded->width, decoded->height) &&
                    !(decoded->width & 1) && !(decoded->height & 1)) {
                    rendered = g_videoRenderer.SetD3D11Frame(
                        reinterpret_cast<ID3D11Texture2D*>(decoded->data[0]),
                        static_cast<UINT>(reinterpret_cast<std::uintptr_t>(decoded->data[1])),
                        decoded->width, decoded->height,
                        result->firstFrame.fullRange, result->firstFrame.bt709, renderError);
                    if (rendered)
                        g_videoRenderer.TrimD3D11ViewCache();
                } else {
                    renderError = L"D3D11先頭フレームの形式が不正です。";
                }
            } else if (decoded &&
                (decoded->format == AV_PIX_FMT_YUV420P ||
                    decoded->format == AV_PIX_FMT_YUVJ420P) &&
                IsSupportedFrameSize(decoded->width, decoded->height) &&
                decoded->data[0] && decoded->data[1] && decoded->data[2]) {
                VideoFrameView view{};
                view.width = decoded->width;
                view.height = decoded->height;
                view.fullRange = result->firstFrame.fullRange;
                view.bt709 = result->firstFrame.bt709;
                view.timestampValid = result->firstFrame.timestampValid;
                view.pts = result->firstFrame.pts;
                view.timeBaseNum = result->firstFrame.timeBaseNum;
                view.timeBaseDen = result->firstFrame.timeBaseDen;
                view.seconds = result->firstFrame.seconds;
                view.planes[0] = decoded->data[0];
                view.planes[1] = decoded->data[1];
                view.planes[2] = decoded->data[2];
                view.strides[0] = decoded->linesize[0];
                view.strides[1] = decoded->linesize[1];
                view.strides[2] = decoded->linesize[2];
                rendered = g_videoRenderer.SetFrame(view, renderError);
            } else {
                rendered = g_videoRenderer.SetFrame(result->firstFrame, renderError);
            }
            if (!rendered) {
                ResetMediaState(window);
                SetStatusMessage(renderError.c_str());
                return;
            }
            SetStatusMessage(L"");
            g_durationSeconds = result->durationSeconds;
            g_videoLoaded = true;
            g_displayedFramePoint = BoundaryPoint{};
            if (result->firstFrame.timestampValid) {
                g_displayedFramePoint.valid = true;
                g_displayedFramePoint.pts = result->firstFrame.pts;
                g_displayedFramePoint.timeBase = AVRational{ result->firstFrame.timeBaseNum, result->firstFrame.timeBaseDen };
                g_displayedFramePoint.seconds = result->firstFrame.seconds;
            }
            UpdateTimelineUi(result->firstFrame.seconds);
            UpdateBoundaryUi();
            EnableWindow(g_playButton, TRUE);
        }
        else
        {
            const std::wstring error = result->error.empty()
                ? L"MP4の解析に失敗しました。" : result->error;
            ResetMediaState(window);
            SetStatusMessage(error.c_str());
        }
    }

    void HandlePlaybackFrame()
    {
        const VideoFrameView* frame = g_playbackSession.PendingFrameView();
        bool rendered = true;
        if (frame) {
            std::wstring error;
            rendered = frame->d3d11
                ? g_videoRenderer.SetD3D11Frame(
                    static_cast<ID3D11Texture2D*>(frame->d3d11Texture),
                    static_cast<UINT>(frame->d3d11ArraySlice),
                    frame->width, frame->height, frame->fullRange, frame->bt709, error)
                : g_videoRenderer.SetFrame(*frame, error);
            if (!rendered) {
                SetStatusMessage(error.c_str());
            } else if (frame->timestampValid) {
                g_displayedFramePoint.valid = true;
                g_displayedFramePoint.pts = frame->pts;
                g_displayedFramePoint.timeBase = AVRational{ frame->timeBaseNum, frame->timeBaseDen };
                g_displayedFramePoint.seconds = frame->seconds;
            }
        }
        // Stop this worker if the renderer cannot present a hardware frame.
        // The AVFrame remains referenced until this acknowledgement is received.
        g_playbackSession.FramePresented(frame == nullptr || rendered);
    }

    void StartOrTogglePlayback(HWND window)
    {
        if (g_sourcePath.empty() || g_isLoading) return;
        double startSeconds = (std::clamp)(
            g_playbackSession.PositionSeconds(), 0.0, g_durationSeconds);
        if (g_seekPreviewActive) {
            // Use the latest requested seek target, not the last decoded frame
            // or a trackbar thumb that may be refreshed by the playback timer.
            startSeconds = (std::clamp)(g_seekPreviewRequestedSeconds,
                0.0, g_durationSeconds);
        }
        if (g_seekPreviewActive) {
            g_seekDragging = false;
            StopSeekPreview(window);
        }
        if (!g_playbackActive) {
            CancelNavigation(window);
            UpdateBoundaryUi();
            if (startSeconds >= g_durationSeconds && g_durationSeconds > 0.0)
                startSeconds = 0.0;
            std::wstring error;
            if (!StartPlaybackWorkers(window, startSeconds, error)) {
                SetStatusMessage(error.c_str());
                return;
            }
            g_playbackActive = true;
            g_playbackPaused = false;
            SetWindowTextW(g_playButton, L"一時停止");
            UpdatePlaybackTimer(window);
            UpdateTimelineUi(CurrentPlaybackPositionSeconds());
        } else {
            g_playbackSession.TogglePause();
            g_playbackPaused = !g_playbackPaused;
            SetWindowTextW(g_playButton, g_playbackPaused ? L"再開" : L"一時停止");
            UpdatePlaybackTimer(window);
            UpdateTimelineUi(CurrentPlaybackPositionSeconds());
        }
    }

    void HandleDroppedFiles(HWND window, HDROP drop)
    {
        if (g_isLoading || g_isSaving)
        {
            DragFinish(drop);
            SetStatusMessage(g_isSaving
                ? L"保存中は新しいファイルを読み込めません。"
                : L"現在のMP4を解析中です。完了後にもう一度ドロップしてください。");
            return;
        }

        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        if (count != 1)
        {
            DragFinish(drop);
            SetStatusMessage(L"一度に読み込めるファイルは MP4 1 個です。");
            return;
        }

        const UINT length = DragQueryFileW(drop, 0, nullptr, 0);
        std::vector<wchar_t> path(length + 1, L'\0');
        DragQueryFileW(drop, 0, path.data(), static_cast<UINT>(path.size()));
        DragFinish(drop);

        // Release the previous file's preview decoder even if the new drop
        // is rejected before StartProbe() can run.
        StopSeekPreview(window);
        g_seekDragging = false;
        g_seekCommitHandled = false;
        CancelNavigation(nullptr);
        g_videoRenderer.ClearFrame();
        SetStatusMessage(L"");
        g_boundaryA = BoundaryPoint{};
        g_boundaryB = BoundaryPoint{};
        g_displayedFramePoint = BoundaryPoint{};
        g_videoLoaded = false;
        UpdateBoundaryUi();

        CancelPlaybackStartup(window);
        g_playbackSession.Stop();
        g_playbackSession.SetPositionSeconds(0.0);
        DiscardQueuedPlaybackMessages(window);
        g_playbackActive = false;
        g_playbackPaused = false;
        UpdatePlaybackTimer(window);
        SetWindowTextW(g_playButton, L"再生");
        EnableWindow(g_playButton, FALSE);
        EnableWindow(g_seekBar, FALSE);
        g_durationSeconds = 0.0;
        ResetTimeLabel();
        g_sourcePath = path.data();
        g_sourceIdentity = LosslessSourceIdentity{};

        if (!HasMp4Extension(g_sourcePath))
        {
            ResetMediaState(window);
            SetStatusMessage(L"対応している入力形式は MP4 のみです。");
            return;
        }

        if (!CaptureLosslessSourceIdentity(g_sourcePath, g_sourceIdentity)) {
            ResetMediaState(window);
            SetStatusMessage(L"元ファイルの識別情報を取得できません。");
            return;
        }
        StartProbe(window, g_sourcePath);
    }

    LRESULT CALLBACK VideoWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        switch (message) {
        case WM_SIZE:
            g_videoRenderer.Resize();
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(window, &ps);
            g_videoRenderer.Render();
            EndPaint(window, &ps);
            return 0;
        }
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    void DrawTimelineOverlay(HWND control, HDC dc)
    {
        RECT client{};
        GetClientRect(control, &client);
        RECT channel = client;
        channel.left += 8;
        channel.right -= 8;
        const int middle = (channel.top + channel.bottom) / 2;
        const int left = channel.left;
        const int right = channel.right;

        HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(DC_BRUSH));
        HGDIOBJ oldPen = SelectObject(dc, GetStockObject(DC_PEN));
        const auto fill = [&](int x1, int y1, int x2, int y2, COLORREF color) {
            RECT rect{ x1, y1, x2, y2 };
            SetDCBrushColor(dc, color);
            FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        };
        const auto xAt = [&](double seconds) {
            const double ratio = g_durationSeconds > 0.0
                ? (std::clamp)(seconds / g_durationSeconds, 0.0, 1.0) : 0.0;
            return left + static_cast<int>(std::llround(ratio * (right - left)));
        };

        fill(client.left, client.top, client.right, client.bottom, RGB(24, 27, 30));
        fill(left, middle - 3, right, middle + 4, RGB(92, 98, 104));

        if (g_videoLoaded && g_durationSeconds > 0.0 &&
            g_boundaryA.valid && g_boundaryB.valid &&
            IsValidBoundaryInterval(g_boundaryA, g_boundaryB)) {
            const int a = xAt(g_boundaryA.seconds);
            const int b = xAt(g_boundaryB.seconds);
            if (b > a) {
                fill(a, middle - 6, b, middle + 7, RGB(45, 115, 190));
                fill(a, middle - 6, b, middle - 4, RGB(105, 170, 225));
            }
        }

        const auto drawMarker = [&](double seconds, COLORREF color, bool isA) {
            const int x = xAt(seconds);
            fill(x - 1, 3, x + 2, client.bottom - 3, color);
            POINT flag[3] = {
                { x, 3 }, { x + (isA ? 8 : -8), 3 }, { x, 11 }
            };
            SetDCBrushColor(dc, color);
            SetDCPenColor(dc, color);
            Polygon(dc, flag, 3);
        };
        if (g_videoLoaded && g_durationSeconds > 0.0) {
            if (g_boundaryA.valid) drawMarker(g_boundaryA.seconds, RGB(65, 220, 115), true);
            if (g_boundaryB.valid) drawMarker(g_boundaryB.seconds, RGB(245, 85, 75), false);
        }

        // During a drag, follow the trackbar's requested position. Otherwise,
        // use the precise playback/frame timestamp instead of the quantized
        // 10,000-step trackbar value, so the playhead aligns with A/B time mapping.
        const double playbackSeconds = g_seekDragging && g_durationSeconds > 0.0
            ? g_durationSeconds * static_cast<double>(
                SendMessageW(control, TBM_GETPOS, 0, 0)) / kSeekRange
            : (std::clamp)(CurrentPlaybackPositionSeconds(), 0.0, g_durationSeconds);
        const int playX = TimelinePlayheadPixel(control, playbackSeconds);
        fill(playX - 1, 1, playX + 2, client.bottom - 1, RGB(255, 255, 255));
        POINT head[3] = { { playX - 6, 1 }, { playX + 6, 1 }, { playX, 10 } };
        SetDCBrushColor(dc, RGB(255, 255, 255));
        SetDCPenColor(dc, RGB(25, 25, 25));
        Polygon(dc, head, 3);

        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
    }

    void StopNavigationRepeat(HWND window, bool preserveDisplayedFrame)
    {
        KillTimer(window, kNavigationRepeatTimerId);
        g_repeatHeld = false;
        g_repeatButton = nullptr;
        if (!g_navigationActive) {
            g_navigationWorker.CancelAndJoin();
            if (preserveDisplayedFrame)
                g_videoRenderer.TrimD3D11ViewCache();
            g_navigationDisplayedFrame.reset();
        }
    }

    LRESULT CALLBACK NavigationButtonSubclassProc(HWND control, UINT message,
        WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR referenceData)
    {
        HWND parent = GetParent(control);
        const auto kind = static_cast<NavigationKind>(referenceData);
        if (message == WM_LBUTTONDOWN && IsWindowEnabled(control)) {
            g_repeatButton = control;
            g_repeatKind = kind;
            g_repeatHeld = true;
            g_suppressNavigationClick = false;
            if (!g_navigationActive) StartNavigation(parent, kind);
            SetTimer(parent, kNavigationRepeatTimerId, kNavigationRepeatInitialDelayMs, nullptr);
        } else if (message == WM_LBUTTONUP && g_repeatButton == control) {
            StopNavigationRepeat(parent);
            g_suppressNavigationClick = true;
        } else if (message == WM_CAPTURECHANGED && g_repeatButton == control &&
            reinterpret_cast<HWND>(lParam) != control) {
            StopNavigationRepeat(parent);
        } else if (message == WM_MOUSEMOVE && g_repeatButton == control && (wParam & MK_LBUTTON)) {
            RECT bounds{};
            GetClientRect(control, &bounds);
            POINT point{ static_cast<int>(static_cast<short>(LOWORD(lParam))),
                static_cast<int>(static_cast<short>(HIWORD(lParam))) };
            if (!PtInRect(&bounds, point)) StopNavigationRepeat(parent);
        } else if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(control, NavigationButtonSubclassProc, subclassId);
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    LRESULT CALLBACK SeekBarSubclassProc(HWND control, UINT message, WPARAM wParam,
        LPARAM lParam, UINT_PTR subclassId, DWORD_PTR referenceData)
    {
        if (message == WM_ERASEBKGND) return 1;
        if (message == WM_PAINT) {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(control, &paint);
            DrawTimelineOverlay(control, dc);
            EndPaint(control, &paint);
            return 0;
        }
        if (message == WM_LBUTTONDOWN) {
            RECT thumb{};
            SendMessageW(control, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&thumb));
            const POINT point{ static_cast<int>(static_cast<short>(LOWORD(lParam))),
                static_cast<int>(static_cast<short>(HIWORD(lParam))) };
            if (!PtInRect(&thumb, point)) {
                RECT channel{};
                SendMessageW(control, TBM_GETCHANNELRECT, 0,
                    reinterpret_cast<LPARAM>(&channel));
                const LONG left = channel.left;
                const LONG right = channel.right;
                const LONG x = (std::clamp)(point.x, left, (std::max)(left, right));
                const int minimum = static_cast<int>(SendMessageW(control, TBM_GETRANGEMIN, 0, 0));
                const int maximum = static_cast<int>(SendMessageW(control, TBM_GETRANGEMAX, 0, 0));
                const int position = right > left
                    ? minimum + static_cast<int>((static_cast<int64_t>(x - left) *
                        (maximum - minimum) + (right - left) / 2) / (right - left))
                    : minimum;
                SendMessageW(control, TBM_SETPOS, TRUE, position);
                HWND parent = GetParent(control);
                SendMessageW(parent, WM_HSCROLL,
                    MAKEWPARAM(TB_THUMBPOSITION, position),
                    reinterpret_cast<LPARAM>(control));
                return 0;
            }
        }
        if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(control, SeekBarSubclassProc, subclassId);
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        switch (message)
        {
        case WM_CREATE:
        {
            const BOOL useDarkTitleBar = TRUE;
            DwmSetWindowAttribute(window, 20, &useDarkTitleBar, sizeof(useDarkTitleBar));
            HMENU systemMenu = GetSystemMenu(window, FALSE);
            if (systemMenu) {
                AppendMenuW(systemMenu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(systemMenu, MF_STRING, kLicenseInfoCommand, L"ライセンス情報");
            }

            g_backgroundBrush = CreateSolidBrush(RGB(0, 0, 0));
            HINSTANCE instance = reinterpret_cast<LPCREATESTRUCTW>(lParam)->hInstance;

            g_videoWindow = CreateWindowExW(0, kVideoWindowClass, L"",
                WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                24, 24, 700, 350, window, nullptr, instance, nullptr);

            g_statusLabel = CreateWindowExW(0, L"STATIC", L"",
                WS_CHILD | SS_LEFT, 20, 622, 700, 24, window, nullptr, instance, nullptr);
            g_seekBar = CreateWindowExW(0, TRACKBAR_CLASSW, L"",
                WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS, 20, 410, 700, 34,
                window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSeekBarId)), instance, nullptr);
            SendMessageW(g_seekBar, TBM_SETRANGEMIN, TRUE, 0);
            SendMessageW(g_seekBar, TBM_SETRANGEMAX, TRUE, kSeekRange);
            SetWindowSubclass(g_seekBar, SeekBarSubclassProc, 1, 0);
            EnableWindow(g_seekBar, FALSE);
            g_timeLabel = CreateWindowExW(0, L"STATIC", L"00:00:00 / 00:00:00", WS_CHILD | WS_VISIBLE | SS_LEFT, 24, 600, 700, 22, window, nullptr, instance, nullptr);
            g_boundaryLabel = CreateWindowExW(0, L"STATIC", L"A: 未指定    B: 未指定",
                WS_CHILD | WS_VISIBLE | SS_LEFT, 24, 625, 700, 22, window, nullptr, instance, nullptr);

            g_setAButton = CreateWindowExW(0, L"BUTTON", L"A設定",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                20, 500, 88, 32, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSetAButtonId)),
                instance, nullptr);
            g_setBButton = CreateWindowExW(0, L"BUTTON", L"B設定",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                116, 500, 88, 32, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSetBButtonId)),
                instance, nullptr);

            g_playButton = CreateWindowExW(0, L"BUTTON", L"再生",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                216, 500, 112, 32, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kPlayButtonId)),
                instance, nullptr);
            EnableWindow(g_playButton, FALSE);

            g_previousFrameButton = CreateWindowExW(0, L"BUTTON", L"前フレーム",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                20, 542, 120, 32, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kPreviousFrameButtonId)), instance, nullptr);
            g_nextFrameButton = CreateWindowExW(0, L"BUTTON", L"次フレーム",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                148, 542, 120, 32, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kNextFrameButtonId)), instance, nullptr);
            g_previousKeyframeButton = CreateWindowExW(0, L"BUTTON", L"前キーフレーム",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                276, 542, 120, 32, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kPreviousKeyframeButtonId)), instance, nullptr);
            g_nextKeyframeButton = CreateWindowExW(0, L"BUTTON", L"次キーフレーム",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                404, 542, 120, 32, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kNextKeyframeButtonId)), instance, nullptr);
            g_lastFrameButton = CreateWindowExW(0, L"BUTTON", L"最終フレーム",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                532, 542, 120, 32, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kLastFrameButtonId)), instance, nullptr);
            g_closeVideoButton = CreateWindowExW(0, L"BUTTON", L"動画を閉じる",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                20, 584, 86, 30, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCloseVideoButtonId)),
                instance, nullptr);
            EnableWindow(g_closeVideoButton, FALSE);
            g_saveButton = CreateWindowExW(0, L"BUTTON", L"保存",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                20, 584, 86, 30, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSaveButtonId)),
                instance, nullptr);
            EnableWindow(g_saveButton, FALSE);
            SetWindowSubclass(g_previousFrameButton, NavigationButtonSubclassProc, 11, static_cast<DWORD_PTR>(NavigationKind::PreviousFrame));
            SetWindowSubclass(g_nextFrameButton, NavigationButtonSubclassProc, 12, static_cast<DWORD_PTR>(NavigationKind::NextFrame));
            SetWindowSubclass(g_previousKeyframeButton, NavigationButtonSubclassProc, 13, static_cast<DWORD_PTR>(NavigationKind::PreviousKeyframe));
            SetWindowSubclass(g_nextKeyframeButton, NavigationButtonSubclassProc, 14, static_cast<DWORD_PTR>(NavigationKind::NextKeyframe));

            HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
            g_playButtonFont = CreateFontW(
                -18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Yu Gothic UI");
            if (!g_playButtonFont)
                g_playButtonFont = font;
            g_keyframeButtonFont = CreateFontW(
                -12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Yu Gothic UI");
            if (!g_keyframeButtonFont)
                g_keyframeButtonFont = font;
            SendMessageW(g_statusLabel, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            SendMessageW(g_saveButton, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            SendMessageW(g_closeVideoButton, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            SendMessageW(g_playButton, WM_SETFONT,
                reinterpret_cast<WPARAM>(g_playButtonFont), TRUE);
            SendMessageW(g_timeLabel, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            SendMessageW(g_boundaryLabel, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            SendMessageW(g_setAButton, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            SendMessageW(g_setBButton, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            SendMessageW(g_previousFrameButton, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            SendMessageW(g_nextFrameButton, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            SendMessageW(g_previousKeyframeButton, WM_SETFONT,
                reinterpret_cast<WPARAM>(g_keyframeButtonFont), TRUE);
            SendMessageW(g_nextKeyframeButton, WM_SETFONT,
                reinterpret_cast<WPARAM>(g_keyframeButtonFont), TRUE);
            SendMessageW(g_lastFrameButton, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            UpdateBoundaryUi();

            std::wstring rendererError;
            if (!g_videoWindow || !g_videoRenderer.Initialize(g_videoWindow, rendererError))
                SetStatusMessage( rendererError.empty() ? L"映像表示領域を作成できません。" : rendererError.c_str());

            DragAcceptFiles(window, TRUE);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
            if (info) {
                RECT minimum{ 0, 0, 858, 304 };
                const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE));
                const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE));
                if (AdjustWindowRectEx(&minimum, style, FALSE, exStyle)) {
                    info->ptMinTrackSize.x = minimum.right - minimum.left;
                    info->ptMinTrackSize.y = minimum.bottom - minimum.top;
                }
            }
            return 0;
        }
        case WM_SIZE:
            g_lastTimelinePlayheadPixel = -1;
            UpdateLayout(window);
            return 0;
        case WM_DROPFILES:
            HandleDroppedFiles(window, reinterpret_cast<HDROP>(wParam));
            return 0;
        case kProbeCompletedMessage:
            HandleProbeCompleted(window);
            return 0;
        case kPlaybackFrameMessage:
            HandlePlaybackFrame();
            return 0;
        case kNavigationCompletedMessage:
            HandleNavigationCompleted(reinterpret_cast<NavigationResult*>(lParam));
            return 0;
        case kSeekPreviewFrameMessage:
            HandleSeekPreviewFrame(reinterpret_cast<SeekPreviewResult*>(lParam));
            return 0;
        case kSaveCompletedMessage:
            HandleSaveCompleted(window, reinterpret_cast<SaveWorkerResult*>(lParam));
            return 0;
        case kPlaybackEndedMessage: {
            const double finalSeconds = CurrentPlaybackPositionSeconds();
            CancelPlaybackStartup(window);
            g_playbackActive = false;
            g_playbackPaused = false;
            UpdatePlaybackTimer(window);
            g_playbackSession.Stop();
            g_videoRenderer.TrimD3D11ViewCache();
            SetWindowTextW(g_playButton, L"再生");
            UpdateTimelineUi(finalSeconds);
            return 0;
        }
        case WM_HSCROLL:
            if (reinterpret_cast<HWND>(lParam) == g_seekBar) {
                const int code = LOWORD(wParam);
                const bool thumbTrack = code == TB_THUMBTRACK;
                const bool discreteMove = code == TB_PAGEUP || code == TB_PAGEDOWN ||
                    code == TB_LINEUP || code == TB_LINEDOWN ||
                    code == TB_TOP || code == TB_BOTTOM;
                if (thumbTrack) {
                    KillTimer(window, kSeekPreviewIdleTimerId);
                    SetTimer(window, kSeekPreviewTimerId, 80, nullptr);
                    const bool startPreview = !g_seekPreviewActive;
                    if (!g_seekDragging)
                        g_lastSeekPreviewRequestedPosition = -1;
                    g_seekDragging = true;
                    g_seekCommitHandled = false;
                    g_seekPreviewPendingCommit = false;
                    if (startPreview) {
                        if (!StartSeekPreview(window)) {
                            g_seekDragging = false;
                            g_seekPreviewPendingCommit = false;
                        } else {
                            // Submit once immediately; subsequent drag requests are
                            // driven only by the 80 ms preview timer.
                            RequestSeekPreviewAtCurrentPosition();
                        }
                    }
                } else if (discreteMove) {
                    KillTimer(window, kSeekPreviewTimerId);
                    KillTimer(window, kSeekPreviewIdleTimerId);
                    g_seekDragging = false;
                    if (!g_seekPreviewActive && !StartSeekPreview(window)) {
                        g_seekDragging = false;
                        g_seekPreviewPendingCommit = false;
                    } else {
                        g_seekPreviewPendingCommit = true;
                        RequestSeekPreviewAtCurrentPosition(true);
                    }
                }

                const bool commit = code == TB_THUMBPOSITION ||
                    (code == TB_ENDTRACK && !g_seekCommitHandled);
                if (commit)
                if (code == TB_THUMBPOSITION)
                    g_seekCommitHandled = true;
                if (code == TB_ENDTRACK)
                    g_seekCommitHandled = false;
                if (commit && g_durationSeconds > 0.0 && !g_sourcePath.empty()) {
                    KillTimer(window, kSeekPreviewTimerId);
                    KillTimer(window, kSeekPreviewIdleTimerId);
                    g_seekDragging = false;
                    if (!g_seekPreviewActive && !StartSeekPreview(window)) {
                        g_seekDragging = false;
                        g_seekPreviewPendingCommit = false;
                    } else {
                        g_seekPreviewPendingCommit = true;
                        RequestSeekPreviewAtCurrentPosition(true);
                    }
                }
                // The custom timeline is painted as one surface. Native trackbar
                // thumb invalidation only covers the new thumb rectangle, which
                // can leave the old custom playhead visible as an afterimage.
                InvalidateRect(g_seekBar, nullptr, FALSE);
                return 0;
            }
            break;
        case WM_TIMER:
            if (wParam == kPlaybackStartupTimerId) {
                HandlePlaybackStartup(window);
                return 0;
            }
            if (wParam == kSeekPreviewTimerId && g_seekDragging && g_seekPreviewActive) {
                RequestSeekPreviewAtCurrentPosition(false, true);
                return 0;
            }
            if (wParam == kSeekPreviewIdleTimerId) {
                if (g_seekPreviewActive && !g_seekDragging &&
                    !g_seekPreviewPendingCommit)
                    StopSeekPreview(window);
                return 0;
            }
            if (wParam == kNavigationRepeatTimerId && g_repeatHeld) {
                SetTimer(window, kNavigationRepeatTimerId, kNavigationRepeatIntervalMs, nullptr);
                if (!g_navigationActive && g_repeatButton && IsWindowEnabled(g_repeatButton))
                    StartNavigation(window, g_repeatKind);
                return 0;
            }
            if (wParam == kUiTimerId && g_playbackActive && !g_playbackPaused &&
                !g_seekDragging && !g_seekPreviewActive && g_durationSeconds > 0.0) {
                UpdateTimelineUi(CurrentPlaybackPositionSeconds(), true);
            }
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xFFF0) == kLicenseInfoCommand) {
                MessageBoxW(window,
                    L"このソフトウェアはFFmpegのライブラリを使用しています。\n"
                    L"FFmpegはGNU Lesser General Public License (LGPL) version 2.1 or laterでライセンスされています。\n"
                    L"FFmpeg n9.1 のソースコードは https://github.com/FFmpeg/FFmpeg/tree/n9.1 で公開されています。\n本アプリでのエンコーダー無効化変更は patches/ffmpeg-disable-encoders.patch に記録されています。\n"
                    L"FFmpeg: https://ffmpeg.org/",
                    L"ライセンス情報", MB_OK | MB_ICONINFORMATION);
                return 0;
            }
            break;
        case WM_COMMAND:
            if (LOWORD(wParam) == kSetAButtonId && HIWORD(wParam) == BN_CLICKED) {
                SetBoundaryFromDisplayedFrame(true);
                return 0;
            }
            if (LOWORD(wParam) == kSetBButtonId && HIWORD(wParam) == BN_CLICKED) {
                SetBoundaryFromDisplayedFrame(false);
                return 0;
            }
            if (LOWORD(wParam) == kPlayButtonId && HIWORD(wParam) == BN_CLICKED) {
                StartOrTogglePlayback(window);
                return 0;
            }
            if (LOWORD(wParam) == kCloseVideoButtonId && HIWORD(wParam) == BN_CLICKED) {
                CloseLoadedVideo(window);
                return 0;
            }
            if (HIWORD(wParam) == BN_CLICKED) {
                if (g_suppressNavigationClick) {
                    g_suppressNavigationClick = false;
                    return 0;
                }
                switch (LOWORD(wParam)) {
                case kPreviousFrameButtonId: StartNavigation(window, NavigationKind::PreviousFrame); return 0;
                case kNextFrameButtonId: StartNavigation(window, NavigationKind::NextFrame); return 0;
                case kPreviousKeyframeButtonId: StartNavigation(window, NavigationKind::PreviousKeyframe); return 0;
                case kNextKeyframeButtonId: StartNavigation(window, NavigationKind::NextKeyframe); return 0;
                case kLastFrameButtonId: StartNavigation(window, NavigationKind::LastFrame); return 0;
                }
            }
            if (LOWORD(wParam) == kSaveButtonId && HIWORD(wParam) == BN_CLICKED)
            {
                if (g_isSaving) {
                    g_cancelSave.store(true);
                    EnableWindow(g_saveButton, FALSE);
                } else SelectOutputPath(window);
                return 0;
            }
            break;
        case WM_DRAWITEM: {
            const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (item && item->CtlType == ODT_BUTTON) {
                const bool disabled = (item->itemState & ODS_DISABLED) != 0;
                const bool pressed = (item->itemState & ODS_SELECTED) != 0;
                const bool playButton = item->hwndItem == g_playButton;
                const bool keyframeButton =
                    item->hwndItem == g_previousKeyframeButton ||
                    item->hwndItem == g_nextKeyframeButton;
                HBRUSH brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                const COLORREF background = playButton
                    ? (disabled ? RGB(38,55,65) :
                        (pressed ? RGB(35,130,180) : RGB(24,105,155)))
                    : keyframeButton
                        ? (disabled ? RGB(36,45,51) :
                            (pressed ? RGB(55,105,130) : RGB(43,82,104)))
                        : (disabled ? RGB(35,35,35) :
                            (pressed ? RGB(72,92,112) : RGB(52,58,64)));
                const COLORREF border = playButton
                    ? (disabled ? RGB(75,90,100) :
                        (pressed ? RGB(190,225,245) : RGB(155,205,235)))
                    : keyframeButton
                        ? (disabled ? RGB(70,82,89) :
                            (pressed ? RGB(155,192,208) : RGB(112,151,168)))
                        : (pressed ? RGB(125,155,185) : RGB(92,98,104));
                const COLORREF previousBrushColor =
                    SetDCBrushColor(item->hDC, background);
                FillRect(item->hDC, &item->rcItem, brush);
                SetDCBrushColor(item->hDC, border);
                FrameRect(item->hDC, &item->rcItem, brush);
                SetDCBrushColor(item->hDC, previousBrushColor);
                wchar_t caption[128]{};
                GetWindowTextW(item->hwndItem, caption, _countof(caption));
                SetBkMode(item->hDC, TRANSPARENT);
                SetTextColor(item->hDC, disabled ? RGB(125,125,125) :
                    ((playButton || keyframeButton) ? RGB(255,255,255) : RGB(235,238,240)));
                HGDIOBJ previousFont = nullptr;
                if (playButton && g_playButtonFont)
                    previousFont = SelectObject(item->hDC, g_playButtonFont);
                else if (keyframeButton && g_keyframeButtonFont)
                    previousFont = SelectObject(item->hDC, g_keyframeButtonFont);
                RECT textRect = item->rcItem;
                InflateRect(&textRect, -4, -2);
                DrawTextW(item->hDC, caption, -1, &textRect,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                if (previousFont)
                    SelectObject(item->hDC, previousFont);
            }
            return TRUE;
        }
        case WM_CTLCOLORSTATIC:
        {
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, RGB(255, 255, 255));
            SetBkColor(dc, RGB(0, 0, 0));
            return reinterpret_cast<LRESULT>(g_backgroundBrush);
        }
        case WM_DESTROY: {
            DragAcceptFiles(window, FALSE);
            KillTimer(window, kUiTimerId);
            StopSeekPreview(window, false);
            StopNavigationRepeat(window, false);
            CancelNavigation(window, false);
            CancelPlaybackStartup(window);
            g_playbackSession.Stop();
        DiscardQueuedPlaybackMessages(window);
            g_cancelSave.store(true);
            if (g_saveThread.joinable()) g_saveThread.join();
            MSG pendingSave{};
            while (PeekMessageW(&pendingSave, window, kSaveCompletedMessage, kSaveCompletedMessage, PM_REMOVE))
                delete reinterpret_cast<SaveWorkerResult*>(pendingSave.lParam);
            g_cancelProbe.store(true);
            if (g_probeThread.joinable())
                g_probeThread.join();
            if (g_backgroundBrush)
                DeleteObject(g_backgroundBrush);
            if (g_playButtonFont &&
                g_playButtonFont != GetStockObject(DEFAULT_GUI_FONT))
                DeleteObject(g_playButtonFont);
            if (g_keyframeButtonFont &&
                g_keyframeButtonFont != GetStockObject(DEFAULT_GUI_FONT))
                DeleteObject(g_keyframeButtonFont);
            PostQuitMessage(0);
            return 0;
        }
        default:
            break;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand)
{
    INITCOMMONCONTROLSEX commonControls{ sizeof(commonControls), ICC_BAR_CLASSES };
    InitCommonControlsEx(&commonControls);
    SetUnhandledExceptionFilter(DiagnosticExceptionFilter);
    std::set_terminate([]() {
        WriteDiagnostic(L"std::terminate called");
        TerminateProcess(GetCurrentProcess(), 3);
    });
    av_log_set_level(AV_LOG_ERROR);

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = VideoWindowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    windowClass.lpszClassName = kVideoWindowClass;
    if (!RegisterClassExW(&windowClass))
        return 1;

    windowClass.lpfnWndProc = WindowProc;
    windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    windowClass.hIconSm = windowClass.hIcon;
    windowClass.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&windowClass))
        return 1;

    HWND window = CreateWindowExW(
        0, kWindowClass, L"無劣化 MP4 カット",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 900, 600,
        nullptr, nullptr, instance, nullptr);

    if (!window)
        return 1;

    ShowWindow(window, showCommand);
    UpdateWindow(window);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}