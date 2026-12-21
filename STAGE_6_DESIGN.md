# Stage 6 design: safe A/B boundaries and timeline navigation

This document translates Stage 6 of the project master plan into an implementation and review checklist. The master plan remains authoritative if any wording differs.

## User-visible behavior

- The user chooses A or B at the current playback position.
- A resolves to the first verified safe start boundary at or after the selected position.
- B resolves to the last verified safe end boundary at or before the selected position. B is an exclusive endpoint.
- The UI displays the actual resolved boundary times to millisecond precision, not only the user's requested positions.
- Saving remains unavailable until A and B are both valid and A is strictly earlier than B.
- If a safe boundary cannot be confirmed, show a concise reason and leave the cut unavailable. Do not guess or silently choose a generic keyframe.
- A/B searches run independently of playback on a worker thread. The seek bar and A/B controls are disabled during the search; playback can continue or be paused. Loading another file cancels the search.

## Codec-specific access-point rules

- H.264: only an IDR access unit is eligible. A generic intra picture, demuxer keyframe flag, or I-frame is not sufficient. An IDR NAL with `nal_ref_idc == 0` is rejected.
- HEVC: only IDR_W_RADL (NAL unit type 19) and IDR_N_LP (type 20) are eligible.
- CRA and BLA are not accepted in the initial implementation.
- Only single-layer HEVC is supported; nonzero `nuh_layer_id` and zero `temporal_id_plus1` are rejected.
- `AV_PKT_FLAG_KEY` is used only to locate candidate sync samples. The candidate's actual NAL units must be inspected.
- MP4 length-prefixed samples are converted to Annex B with FFmpeg's standard MP4-to-Annex-B bitstream filter before parsing.
- FFmpeg's H.264/HEVC parser must confirm exactly one complete access unit and identify it as a key picture. Multiple slices within one access unit are allowed; multiple access units in one sample are rejected.
- Reject malformed, ambiguous, multi-access-unit, or unsupported packet layouts rather than attempting recovery.

## Search strategy

- Use FFmpeg's MP4 demuxer seek/index to move near the selected position, then inspect only nearby candidate sync samples. Do not build a full-file keyframe list or scan the entire file.
- A search chooses the first verified IDR candidate with presentation timestamp at or after the requested position.
- B search keeps the last verified IDR candidate at or before the requested position and stops when it reaches the first candidate after that position.
- Candidate ordering and comparisons use packet PTS in the video stream's `time_base`. PTS and DTS are not treated as interchangeable.
- No index-entry pointer is retained across FFmpeg calls.
- If timestamps are missing, non-monotonic, or the local search limit is reached before the boundary can be established, reject the boundary.
- Run the search on a worker thread. File loading cancels and joins the worker; the seek bar is disabled while the search is active.

## Timeline navigation controls

Stage 6 also includes the following visible controls: previous frame, next frame, previous keyframe, next keyframe, and last frame. Together with A, B, and play/pause, all eight requested operations must be present before Stage 6 user acceptance.

- Frame stepping is based on decoded video frames in presentation order and their actual timestamps. Do not approximate a frame step by adding or subtracting a guessed frame duration.
- Keyframe navigation is a playback-navigation convenience, not a safe-cut decision. It may use demuxer/decoder keyframe identification, but must never treat that result as proof of an H.264/HEVC-safe A/B boundary.
- Previous/next navigation must choose a frame strictly before/after the currently displayed frame. Repeated presses must progress one frame/keyframe at a time without skipping due to B-frame decode order.
- Last-frame navigation displays the last successfully decoded video frame, not a seek to container duration (which is normally beyond the final frame).
- Navigation decoding runs off the UI thread. A new navigation request, seek, file load, or playback start cancels or supersedes stale work; stale frames must not overwrite a newer selection.
- Navigation stops synchronized audio and leaves playback paused at the selected frame. The user can resume with the existing play/pause control.
- Unsupported or ambiguous timestamps produce a clear status message rather than a guessed position.
- Keep the controls compact and consistent with the existing minimal black/white UI. Keyboard shortcuts are not required.

## UI integration

- Add explicit A and B buttons and a compact readout of the resolved A/B times.
- Keep the existing timeline as the user's position selector.
- The B endpoint is explicitly exclusive.
- Preserve the existing black/white minimal UI and avoid adding a detailed media-information panel.
- The existing output-path selector remains disabled until A/B form a valid interval. Stage 6 does not perform a save.

## Tests and acceptance

- Unit-test NAL-unit classification with valid and invalid H.264/HEVC examples, including non-IDR I-frames, HEVC CRA/BLA, invalid H.264 IDR reference marking, HEVC multilayer headers, malformed lengths, and truncated NALs.
- Exercise FFmpeg's MP4-to-Annex-B filters and parsers with deterministic synthetic samples: a multi-slice single access unit must be accepted, while multiple access units in one sample must be rejected.
- Test A/B ordering, equality rejection, and timestamp comparisons across time bases.
- Add deterministic tests for navigation frame selection around B-frames, adjacent keyframes, start/end-of-file behavior, missing timestamps, and stale/cancelled requests where practical.
- Build and run CTest on the existing Windows x64 GitHub Actions runner.
- User acceptance must confirm that A/B can be set while playing or paused, that displayed values are the actual safe boundaries, that all eight controls behave correctly, and that invalid intervals cannot select an output path.
- Do not claim packet-copy output works in Stage 6; that is Stage 7.


## Final UI refinement (2026-12-18)

- Draw the accepted A and B boundary positions on the existing timeline, with the interval between them visibly distinguished from the unselected portion. Keep the current playback position visible as the timeline thumb. The markers represent the actual accepted safe boundaries, not the originally requested timestamps. B remains an exclusive endpoint.
- Keep the timeline implementation local to the Win32 UI and use lightweight GDI drawing. Do not create a full keyframe index, thumbnails, waveform, or a separate timeline-rendering subsystem.
- Frame and keyframe step buttons perform one step immediately on mouse-down. Holding the mouse button repeats the same operation after a short initial delay, then at a restrained interval. Releasing the button or losing mouse capture stops repetition. Only one navigation decode worker may run at a time; a repeat tick is skipped while the previous step is still running.
- Use owner-drawn Win32 buttons to keep their appearance stable and avoid standard-button focus/press repaint flicker. Match a compact Avidemux-inspired size, spacing, and neutral palette without adding Qt or another UI dependency. Exact pixel identity across Avidemux versions, Windows themes, and DPI settings is not a requirement.
- Remove the persistent file-name and output-path information panels. The loaded file name remains in the window title; the output path is requested only when the user chooses the save destination. Keep only a compact time/boundary readout and concise status/error feedback needed to operate safely.
- This refinement does not change boundary selection, codec acceptance, or media processing behavior.

## Follow-up UI refinement (2026-12-18)

- The A/B band and marker positions are calculated using the native trackbar thumb geometry for the corresponding trackbar values. This keeps the overlay aligned with the control's own value-to-pixel mapping rather than an independent proportional estimate.
- Draw the playhead indicator after the selection band and A/B markers so the current position remains visible above them.
- Keep the A/B, play/pause, five navigation, and save-destination controls on one compact row.
- A seek commit resumes playback only if playback was actively running before the seek. A seek while paused or stopped remains paused/stopped. Avoid processing both thumb-position and end-track notifications as separate commits.
- Drag-time video preview is intentionally deferred. The current playback/decoder path is not a lightweight preview API; repeatedly starting it during pointer movement could increase CPU use and introduce UI latency. The current behavior performs the actual seek after the drag is released, preserving the lightweight design.


## Timeline rendering and drag preview refinement (2026-12-18)

- Draw the seek timeline in one owner-controlled GDI paint pass. Do not draw markers afterward with GetDC, because later native control repainting can erase the overlays.
- Render the A marker as a clearly visible green flag/line, the B marker as a red flag/line, and the valid A-to-B interval as a solid blue band. Render the white playhead last.
- Keep the nine controls in this order: previous frame, next frame, previous keyframe, next keyframe, A, play/pause, B, last frame, save.
- Drag preview uses one worker thread and keeps one input/decoder open for the duration of the drag. The UI submits the latest seek target at most every 80 ms during pointer dragging. The final released position is still submitted immediately and must be matched exactly. The owner-drawn timeline is fully invalidated on preview and playback-position updates to prevent stale playhead trails. Outside dragging, the playhead uses the precise playback/frame timestamp rather than the quantized trackbar position. If a newer request arrives during decoding, stop processing the obsolete target at the next packet/frame boundary, discard its result, and seek to the newest requested position. Keep one worker and one decoder; never run overlapping preview decodes.
- Preview decoding uses video only and seeks backward to the demuxer's preceding seek point. It decodes in presentation order until it has the first frame at or after the requested position, then compares that frame with the immediately preceding decoded frame and displays whichever timestamp is closer (ties prefer the preceding frame). At end of input, display the final available frame. This selects the closest actual frame; it does not invent intermediate frames or assume a constant frame rate.
- Keep only the immediately preceding decoded frame while searching; do not add a multi-frame cache. Do not decode audio, generate thumbnails, or build a pre-generated keyframe catalogue.
- The FFmpeg I/O interrupt callback observes worker shutdown and explicit cancellation of a backward seek. A newer forward drag request does not interrupt the active GOP decode: the worker finishes the current target, discards its stale UI result, and retains the latest decoded frame as its forward cursor. Nearby forward moves reuse that cursor; a large forward jump seeks to an indexed point. Additional frames already emitted from the current packet are drained before reusing the decoder position. A backward request cancels active work, invalidates the forward cursor, and seeks backward for correctness. Only one decoder worker is active; no multi-frame cache is added. The UI still rejects any result whose serial is stale.
- During thumb dragging, completed intermediate preview frames are also posted and displayed in monotonically increasing request-serial order. This prevents a 25 ms request cadence from invalidating every frame that takes longer than 25 ms to decode. The thumb may temporarily lead the displayed frame while decoding catches up. After release, only the exact final request serial is accepted, so the committed still frame always corresponds to the final thumb position. Discrete timeline clicks still wait for their exact request. A discrete click requests one preview frame and commits when that result arrives; releasing a drag submits the final position and waits for its matching preview result. Do not start the normal playback or audio workers merely to display a paused still frame. If playback was running before the seek, resume from the selected decoded frame after the preview result arrives; if it was paused or stopped, leave it inactive at that frame. The Play control starts normal playback from that displayed position. Stop the preview worker after the committed result, and discard stale queued preview frames.

- The seek bar's internal position range is 10,000,000 units across the media duration, rather than a coarse 10,000-unit scale. This reduces time quantization for long videos; actual displayed output remains the nearest decoded presentation frame. Do not snap drag positions to whole seconds or keyframes.


## Preview responsiveness and playback startup refinement (2026-12-18)

- Normal renderer frame presentation must not append verbose diagnostic records to disk. Keep the detailed renderer trace behind the opt-in `MP4LOSSLESSCUT_VERBOSE_RENDER_DIAGNOSTICS` compile definition; normal builds perform no per-frame diagnostic file I/O. User-visible rendering errors remain reported through the existing error path.
- Drag-time preview requests are throttled to 80 ms. This is a request cadence, not a promised frame rate. The worker remains single-threaded and coalesces pending positions; the exact final position is still requested on release and must be displayed before the seek is considered committed.
- Reuse the existing decoder cursor for nearby forward movement. For forward jumps greater than 1.5 seconds, seek through the demuxer to a preceding indexed seek point rather than decoding every intervening frame. Backward movement continues to seek for correctness. No keyframe catalogue or frame cache is introduced.
- Playback startup uses a shared readiness gate. The video worker reports success only after the first displayable frame at or after the requested start position has been decoded and copied; the audio worker reports readiness after its decoder/output setup, or reports ready-without-audio when no usable audio stream exists. The UI releases both workers only after both have reported readiness. This prevents the audio clock from advancing during video demuxer/decoder initialization. If video initialization fails, startup is cancelled and reported. If audio is unavailable, video playback falls back to its monotonic wall clock.
- If Play is pressed while a seek preview is still pending, start from the current seek-bar target, not the last frame timestamp that happened to reach the display. This preserves the user's selected position even when the preview image has not arrived yet.

- When an audio stream is available, the video worker holds its first frame until the audio output clock is active. If audio is absent or initialization fails, the video worker uses its monotonic fallback clock instead.

- During thumb dragging, repeated WM_HSCROLL notifications update the thumb but do not each launch a decode request. Submit one initial preview immediately, then use the 80 ms timer for intermediate requests; the release/commit request remains immediate and exact.


## Paused seek preview reuse and selected-position preservation (2026-12-18)

- Keep the seek-preview worker, its open FFmpeg input, and decoder alive after a paused seek is committed. The worker waits idle for the next request; it does not continuously decode or run an additional decoder.
- Reuse that worker for subsequent seek-bar clicks to avoid reopening the file, probing stream information, and recreating the decoder for every click.
- Do not let the ordinary playback UI timer overwrite the seek-bar thumb while the preview worker is active.
- When playback starts during a pending preview, use the latest requested seek target as the playback start position rather than the last decoded/displayed frame position.
- Stop the idle preview worker before frame/keyframe navigation or normal playback. Stop it on file replacement and application shutdown as before.


## Latest-click preview priority (2026-12-18)

- Discrete seek-bar clicks and committed positions immediately cancel any active obsolete preview decode, regardless of whether the new target is forward or backward. The worker then processes the newest pending request; obsolete decode results are discarded by serial validation.
- Forward decoder-cursor reuse remains enabled for ordinary drag preview requests, avoiding unnecessary cancellation and repeated seeks while the pointer moves right. Backward drag requests still cancel active work when needed for correctness.
- Only one preview decoder remains active. No parallel decoding, multi-frame cache, or audio decoding is introduced. The latest clicked position is prioritized over completing an older click's decode.

## Click-preview performance review (2026-12-21)

- Temporary discrete-click timing instrumentation was used to confirm the selected decoder and measure request-to-display, decode, transfer/copy, and rendering costs. The user-provided latest measurements confirm D3D11VA selection and substantially lower latency than the earlier software-decoding path.
- The detailed timing fields and per-click log output are removed from normal builds after this review. Keep only concise failure and unhandled-exception diagnostics; do not perform routine file I/O during normal playback or preview.
- Do not change the single-worker, latest-request-wins preview design based on speculative micro-optimizations.

## Current completion status (2026-12-21)

Stage 6 is **not complete**. The implementation includes the A/B boundary search, navigation controls, timeline overlays, and click/drag preview worker. The user has supplied click-preview measurements confirming D3D11VA selection; the detailed timing instrumentation has served its purpose and is removed. Final Stage 6 acceptance remains pending. Do not begin Stage 7 until the acceptance conditions above are met.

The public migration's GitHub Actions run #19 completed successfully before this optimization set. The next build must verify the encoder-disabled FFmpeg configuration, the reduced diagnostics, native tests, and the two artifact packages.


## Preview acceleration and packaging refinement (2026-12-21)

- The seek-preview decoder attempts FFmpeg D3D11VA hardware decoding when the codec and driver expose a compatible hardware configuration. If hardware setup or decoder opening fails, it recreates a software decoder. FFmpeg's automatic decoder thread count and frame/slice threading are enabled for either path.
- D3D11VA hardware frames are transferred to system memory for the existing renderer. NV12 frames are supported and converted to the renderer's planar YUV420 representation. Direct GPU-surface rendering is intentionally not implemented because it would require a larger renderer/device-sharing redesign and is not justified by current results.
- The seek-preview result records whether FFmpeg's format callback actually selected D3D11VA. Discrete-click timing diagnostics include this selected decoder mode, so an attempted hardware setup is not mistaken for confirmed hardware decoding.
- The user reports that click preview is now substantially faster and the seek-head afterimage is no longer observed. Their latest Z measurements show approximately 68–500 ms total request-to-display for the supplied samples, compared with roughly 446–2,288 ms in the earlier measurements. This is a user-reported test result, not a general performance guarantee.
- The latest user-provided measurements show indexed seek time is negligible; decode and hardware-frame transfer/copy remain the main variable costs. No large frame cache, full-file keyframe index, or parallel preview decoder should be added. FFmpeg encoder modules are disabled at build time because this application does not encode; decoder modules remain enabled. Normal-path click timing and verbose renderer/audio progress logging have been removed, while failure and unhandled-exception diagnostics remain. Do not introduce normal-playback hardware decoding or more complex GPU transfer paths without evidence of a real CPU bottleneck.
- The GitHub Actions workflow runs on pushes to `main` and also supports manual dispatch. It uploads the application artifact `MP4LosslessCut-windows-x64` with one-day retention. The companion `MP4LosslessCut-ffmpeg-source` artifact is generated only when FFmpeg build inputs change or when manually refreshed, and is retained for 90 days. The source package includes the exact corresponding source, license, pinned vcpkg recipe and patches, project encoder-disable patch, and build materials. The app's license dialog points to the companion source archive.
- Stage 6 remains **in progress**. Verify the next successful build, confirm the FFmpeg configure log contains `--disable-encoders`, compare the resulting DLL/package sizes, and complete the remaining user-acceptance checks before starting Stage 7. Keep only concise failure diagnostics in the finished application.
