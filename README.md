# MP4LosslessCut

A lightweight Windows x64 application for inspecting MP4 video and selecting safe cut boundaries without re-encoding.

## Current development status

The project has completed its Stage 6 navigation and A/B-boundary interface work.

Implemented in the current source:
- MP4 file loading and video/audio playback.
- Frame and keyframe navigation.
- A/B boundary selection with codec-aware access-point inspection.
- H.264 IDR and HEVC IDR access-point checks; ambiguous or unsupported cases are rejected rather than guessed.
- Native Win32 interface and Direct3D-based video presentation.

**Lossless packet-copy saving and output verification (Stages 7 and 8) are not implemented yet.** The current application therefore does not yet produce cut video files. Seek-preview responsiveness also remains an area for further refinement.

See [STAGE_6_DESIGN.md](STAGE_6_DESIGN.md) for the Stage 6 behavior and technical constraints, and [TESTING.md](TESTING.md) for automated test coverage and its limitations.

## Build and automated tests

The GitHub Actions workflow is manually triggered and runs on the standard `windows-2022` hosted runner. It builds the application, runs the native CTest suite, and checks runtime dependencies.

The workflow intentionally does not upload or publish EXE/DLL artifacts. FFmpeg source, exact build configuration, and the corresponding license-compliance materials must be prepared and verified before distributing binaries.

## Dependencies

- C++20 and the Windows SDK / MSVC toolchain.
- FFmpeg 9.1, resolved through the pinned vcpkg baseline in `vcpkg.json`.

## License and reuse

This repository is published for source visibility and development tracking. **No license is granted for copying, modifying, or redistributing this project's code.** No third-party license is changed by this statement. FFmpeg and other dependencies remain subject to their own licenses.
