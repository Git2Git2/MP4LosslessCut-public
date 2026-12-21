# Stage 7 design: lossless packet-copy output

## Status

Stage 7 is in progress. The first increment adds and tests pure packet-interval selection rules. It does not yet write MP4 files and does not enable the Save operation.

## Non-negotiable behavior

- Never modify the source file.
- Never re-encode video or audio.
- Write to a new temporary file in the destination directory.
- Never overwrite an existing destination.
- Promote the temporary file to the requested name only after the muxer has closed successfully and the minimum Stage 7 checks pass.
- Cancellation or any error leaves no completed-looking output; remove the temporary file when possible.
- Fail closed when timestamps, stream mapping, packet order, or boundary identity cannot be established.

## Boundary model

The selected interval is [A, B). A and B are the actual verified video access-point timestamps, not the raw seek-bar positions. B is exclusive.

The writer must reopen the source and independently verify that the selected video stream and both boundary packets still match the saved boundary descriptors. The first copied video packet must be the A boundary. The B boundary packet must be encountered in demux/decode order and must not be written.

Do not infer the end of the video interval from the first packet whose PTS is greater than B: presentation timestamps can be reordered relative to decode order. The exact B access-point packet is the stop marker. A missing or mismatched marker is a hard failure.

## Packet selection policy

The pure policy in `src/packet_copy_logic.h` operates only after timestamps and durations have been rescaled to a common integer time base.

- Video packets before A are skipped.
- Video packets in [A, B) are candidates for packet copy.
- The exact B packet marks the exclusive end and is not copied.
- A video packet beyond B before the exact B marker is treated as ambiguous and rejected.
- Audio packets are selected by their presentation intervals. Packets that overlap A retain a negative relative presentation timestamp; packets that overlap B have their duration shortened to B.
- Missing timestamps, invalid durations, arithmetic overflow, and ambiguous intervals are rejected.

The audio policy is only a selection rule. It is **not yet proof** that the MP4 muxer represents partial AAC/AC-3/E-AC-3 packet durations exactly. Before enabling saving, real-file experiments must verify negative timestamps, MP4 edit-list behavior, leading/trailing packet clipping, and playback synchronization. If the muxer cannot represent the requested interval without audible extra samples or gaps, the writer must reject that file rather than silently accept a degraded cut.

## Timestamp and muxing requirements

- Preserve compressed packet payloads and codec parameters; do not decode/re-encode during saving.
- Rescale PTS, DTS, and duration with FFmpeg rational-time-base functions; do not assume a fixed frame rate or a 30 kHz timescale.
- Preserve required packet side data and stream metadata where supported.
- Keep video decode order and monotonic DTS requirements intact.
- Use the MOV/MP4 muxer and verify the output stream time bases after writing the header.
- Do not silently discard audio or rewrite timestamps to hide inconsistencies.
- Reject unsupported or ambiguous stream layouts.

## File safety and cancellation

- Capture source identity/size/last-write metadata before writing and verify it again before final promotion.
- Create the temporary file with exclusive creation semantics in the same directory as the destination.
- Refuse a destination that resolves to the source file or already exists.
- Check cancellation during demuxing and muxing; close FFmpeg contexts before deleting the temporary file.
- Do not report success until the temporary file is closed and atomically promoted without replacing an existing file.

## Test progression

1. Pure packet selection tests (added in this increment).
2. Synthetic timestamp tests for reordered video PTS, DTS monotonicity, nonzero stream start times, and cross-time-base rescaling.
3. Real MP4 packet-copy tests for H.264/AAC and HEVC/AAC where available.
4. Reopen output and inspect stream parameters, packet timestamps, first/last video access points, and audio coverage.
5. Decode boundary regions and compare decoded compressed-stream identity/metadata as appropriate.
6. Verify cancellation, destination collision, source mutation, and temporary-file cleanup.

Stage 7 is complete only when the application creates a usable new MP4 without re-encoding and without modifying the source. Stage 8 remains responsible for the broader post-save verification before the final output name is accepted.
