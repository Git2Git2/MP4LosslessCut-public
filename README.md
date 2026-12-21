# MP4LosslessCut

A lightweight Windows x64 application for inspecting MP4 video and selecting safe cut boundaries without re-encoding.

## Current development status

The project is still in Stage 6. Navigation controls, H.264/HEVC A/B boundary search, and native logic tests are present, but Stage 6 has not passed final user acceptance. The D3D11VA preview path and timeline repaint fixes substantially improved seek responsiveness and removed the reported playhead afterimage; the latest user-provided logs confirm that D3D11VA was actually selected. Final Stage 6 acceptance remains pending.

Implemented in the current source:
- MP4 file loading and video/audio playback.
- Frame and keyframe navigation.
- A/B boundary selection with codec-aware access-point inspection.
- H.264 IDR and HEVC IDR access-point checks; ambiguous or unsupported cases are rejected rather than guessed.
- Native Win32 interface and Direct3D-based video presentation.

**Stage 6 remains in progress.** The current application does not yet produce cut video files; Stage 7 packet-copy saving and Stage 8 output verification have not started. The latest click-preview measurements have been reviewed and temporary timing instrumentation has been removed. The remaining Stage 6 work is final acceptance checks.

See [STAGE_6_DESIGN.md](STAGE_6_DESIGN.md) for the Stage 6 behavior and technical constraints, and [TESTING.md](TESTING.md) for automated test coverage and its limitations.

## Build and ZIP artifact

The GitHub Actions workflow runs automatically on pushes to `main` and can also be started manually. It uses the standard `windows-2022` hosted runner. It builds the application, runs the native CTest suite, checks runtime dependencies, prepares the corresponding FFmpeg source/build materials only when FFmpeg build inputs change (or when manually requested), creates the application ZIP on every build, and uploads separate artifacts. The application artifact is retained for one day; the FFmpeg source/build artifact is retained for 90 days.

`MP4LosslessCut-windows-x64.zip` contains the application executable, required FFmpeg DLLs, build information, and third-party notices. `MP4LosslessCut-ffmpeg-source.zip` contains the exact FFmpeg n9.1 source archive plus the pinned vcpkg port recipe, upstream vcpkg patch set, project patch that disables all encoders, generated build script, configure log, and build output log used for the DLL build. FFmpeg encoders are disabled because the application decodes media and performs packet-copy cuts rather than encoding. Download the companion source archive when you need the corresponding-source and detailed license/build materials. The workflow verifies the upstream source archive SHA-512 and rejects build logs that enable GPL, nonfree, or LGPLv3-only options. This is a reproducibility and compliance safeguard, not a legal opinion; the package should still be reviewed before broader redistribution. The application also exposes an unobtrusive license-information entry in the window's system menu.

Artifacts from this public repository are publicly accessible while retained. No Releases or external announcements are configured.

## Dependencies

- C++20 and the Windows SDK / MSVC toolchain.
- FFmpeg 9.1, resolved through the pinned vcpkg baseline in `vcpkg.json`.
- FFmpeg is dynamically linked; the selected vcpkg features are `avcodec`, `avformat`, and `swresample`, with the required `avutil` dependency. FFmpeg encoder support is disabled; decoder support remains available.

## License and reuse

This repository is published for source visibility and development tracking. **No open-source license is granted for general copying, modification, or redistribution of this project's code.** However, while this repository is public, GitHub's Terms of Service allow other GitHub users to view and fork it within GitHub. Making the repository private later does not remove copies or forks already made. No third-party license is changed by this statement. FFmpeg and other dependencies remain subject to their own licenses; the corresponding FFmpeg source and build materials are supplied in the companion source ZIP.
