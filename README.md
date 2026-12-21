# MP4LosslessCut

A lightweight Windows x64 application for inspecting MP4 video and selecting safe cut boundaries without re-encoding.

## Current development status

The project has completed its Stage 6 navigation and A/B-boundary interface work. Stage 7 packet-copy work has resumed; the first increment establishes and tests conservative packet-interval selection rules.

Implemented in the current source:
- MP4 file loading and video/audio playback.
- Frame and keyframe navigation.
- A/B boundary selection with codec-aware access-point inspection.
- H.264 IDR and HEVC IDR access-point checks; ambiguous or unsupported cases are rejected rather than guessed.
- Native Win32 interface and Direct3D-based video presentation.

**The packet-copy writer and output verification (Stages 7 and 8) are not implemented yet.** The current application therefore does not yet produce cut video files. Seek-preview responsiveness also remains an area for further refinement.

See [STAGE_6_DESIGN.md](STAGE_6_DESIGN.md) for the Stage 6 behavior, [STAGE_7_DESIGN.md](STAGE_7_DESIGN.md) for the resumed packet-copy design, and [TESTING.md](TESTING.md) for automated test coverage and its limitations.

## Build and ZIP artifact

The GitHub Actions workflow is manually triggered and runs on the standard `windows-2022` hosted runner. It builds the application, runs the native CTest suite, checks runtime dependencies, prepares the corresponding FFmpeg source/build materials, creates a Windows x64 ZIP, verifies the ZIP contents, and uploads it as a short-lived Actions artifact (one-day retention).

The ZIP contains the application executable, required FFmpeg DLLs, build information, third-party notices, and the exact FFmpeg n9.1 source archive plus the pinned vcpkg port recipe, patch set, generated build script, configure log, and build output log used for the DLL build. The workflow verifies the upstream source archive SHA-512 and rejects build logs that enable GPL, nonfree, or LGPLv3-only options. This is a reproducibility and compliance safeguard, not a legal opinion; the package should still be reviewed before broader redistribution. The application also exposes an unobtrusive license-information entry in the window's system menu.

Artifacts from a public repository are publicly accessible while retained. No Releases, automatic build triggers, or external announcements are configured.

## Dependencies

- C++20 and the Windows SDK / MSVC toolchain.
- FFmpeg 9.1, resolved through the pinned vcpkg baseline in `vcpkg.json`.
- FFmpeg is dynamically linked; the selected vcpkg features are `avcodec`, `avformat`, and `swresample`, with the required `avutil` dependency.

## License and reuse

This repository is published for source visibility and development tracking. **No open-source license is granted for general copying, modification, or redistribution of this project's code.** However, while this repository is public, GitHub's Terms of Service allow other GitHub users to view and fork it within GitHub. Making the repository private later does not remove copies or forks already made. No third-party license is changed by this statement. FFmpeg and other dependencies remain subject to their own licenses; the corresponding FFmpeg source and build materials are included in the application ZIP.
