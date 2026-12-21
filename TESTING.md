# Testing

## Automated CI

The manually triggered workflow `.github/workflows/windows-build.yml` runs on GitHub's standard `windows-2022` hosted runner.

It performs:
1. CMake configuration with the pinned vcpkg baseline and the repository's x64 static-CRT triplet.
2. Release compilation of the application and native test executables.
3. CTest execution with failure output enabled.
4. Runtime dependency inspection to detect dynamic MSVC runtime dependencies.

The workflow uploads the verified Windows x64 ZIP as a GitHub Actions artifact with a one-day retention period. Artifacts in a public repository are publicly accessible while retained.

## Native test targets

### `stage6_nal_tests`

Covers H.264 and HEVC NAL/access-unit classification, including:
- H.264 IDR versus non-IDR intra pictures.
- HEVC IDR, CRA, and BLA classifications.
- Invalid H.264 IDR reference marking.
- HEVC layer and temporal header validation.
- Malformed or truncated NAL length/data.
- Access-unit count and boundary validity conditions.

### `stage6_navigation_tests`

Covers deterministic navigation candidate selection:
- Previous/next frame and keyframe direction.
- Final-frame candidate behavior.
- Search stopping conditions.

### `stage7_packet_copy_tests`

Covers conservative packet interval selection rules:
- Video inclusion within [A, B) and exclusive B handling.
- Rejection when the exact B marker is skipped or timestamps are missing.
- Audio packets overlapping either boundary and duration clipping decisions.
- Invalid durations and timestamp arithmetic overflow.

These are pure policy tests; they do not test FFmpeg muxing or establish that partial compressed audio packets are represented exactly in MP4.

## Important coverage limits

Passing these tests does **not** establish end-to-end correctness of video decoding, GPU rendering, audio/video synchronization, long-duration playback, or seek-preview responsiveness. Those depend on runtime integration and hardware and are not fully covered by the current native tests.

The Stage 6 design and user-acceptance checks are documented in [STAGE_6_DESIGN.md](STAGE_6_DESIGN.md). Stage 7 packet-copy saving and Stage 8 output verification require their own tests before those features can be considered complete.
