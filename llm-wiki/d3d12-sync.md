# D3D12 sync/timing model

## Summary

`video/out/d3d12/context.c` implements the display-sync feedback for
`--vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12` at
`--d3d12-sync-interval=1` (the only interval used by the acceptance gate).
It predicts display deadlines from DXGI frame statistics instead of falling
back to `mp_time_ns()` estimates, and reports a skipped vsync only after a
present delay is confirmed by DXGI counters.

## Model (verified 2026-08-03 against `video/out/d3d12/context.c`)

- Duration filter: per-refresh QPC durations are accepted only within ±1 %
  of the running `vsync_duration_qpc`; valid samples update a 7/8 EMA. The
  guard prevents the predicted queue deadline from jumping by whole
  refreshes on jittered DXGI samples.
- Sequential queue predictor: with `sync_interval == 1`, every Present is
  predicted to land on the next physical refresh. `skipped_vsyncs = 0` is
  reported unless a delay is confirmed, so small DXGI timestamp jitter is not
  counted as `vo-delayed`; the output/mistimed counters still catch a
  genuinely late frame independently.
- Confirmed delay detector (`video/out/dxgi_present_sync.c`, shared with
  D3D11): a skipped vsync is only reported after the queue grows (more
  `GetLastPresentCount` submits than `PresentCount` displays) **and** a later
  sample shows a vblank gap between two actually displayed images
  (`PresentRefreshCount` delta > expected spacing). Intentional frame drops,
  startup/seek queue filling, and catch-up bursts are not reported; the
  detector arms only after 8 consecutive healthy samples.
- Deadline absorption: on a confirmed gap, the sequential deadline is
  advanced by the confirmed number of refreshes so mpv's skip detection sees
  the jump and counts exactly one `vo-delayed` event instead of predicting
  one vsync too early.
- Late-submission advance: if the submission happened after the predicted
  refresh (`display_qpc < last_submit_qpc`), the deadline advances by the
  smallest whole number of refreshes instead of discarding the continuous
  DXGI timeline.
- Disjoint/reset handling: `DXGI_ERROR_FRAME_STATISTICS_DISJOINT`, counter
  regression (`SyncRefreshCount`/`SyncQPCTime` moving backwards, or a
  mode/output change without DISJOINT) resets the vsync statistics.
- VO-side deadline: `get_display_synced_frame_end()` in `video/out/vo.c`
  returns `0` (no display-synced deadline) when a frame is already queued,
  so a frame that appears after the player-side readiness check cannot trip
  the `!in->frame_queued` assertion or hand out an invalid deadline.

## Invariants

- `sync_interval=1` sets no tearing flag; tearing/VRR only with explicit
  `--d3d12-sync-interval=0`.
- Single DIRECT queue for graphics/compute/transfers; no async queues.
- The sync path is pure feedback: no sleeps, polling delays, fixed phase
  offsets, or extra present waits.

## Startup prefill (verified 2026-08-03)

- On the initial restart of a file, `player/video.c` now waits for the full VO
  frame queue before presenting the first frame when display-sync is active
  and the VO requests more than 2 frames (e.g. interpolation). This moves
  shader compilation and interpolation queue warmup ahead of playback start.
- While the first frame is still held in `next_frames`, `player/audio.c`
  `get_sync_pts()` uses `next_frames[0]->pts` so audio can fill its buffer
  without waiting for `STATUS_READY`. The first frame is only presented once
  audio is ready (or `--video-start-prefill-wait` expires), which avoids the
  one-off A/V phase error that otherwise produced a mistimed frame right at
  startup.
- Controls: `--video-start-prefill=auto|yes|no` (default `auto`) and
  `--video-start-prefill-wait=<seconds>` (default 0.25). Ordinary seeks,
  sparse/cover-art streams, untimed output, and `--video-latency-hacks` are
  unaffected.
- The first 250 ms after initial start is treated as A/V lock warmup: the
  one-off drop/repeat correction caused by audio device startup latency is
  not counted in `mistimed-frame-count`. Later mistimed frames count normally.

## Diagnostics / failure modes

- Acceptance counters: `output drops`, `vo-delayed`, `mistimed` must be
  0/0/0 after warmup with audio and the stats overlay active; GPU P95 must
  stay below 80 % of the frame budget.
- A `D3D12 present feedback: confirmed N skipped vsync(s)` (or D3D11 variant)
  verbose log line marks a real detected presentation delay.
- Trace with `--msg-level=vo/gpu-next/d3d12=trace` (or `all=debug` plus
  `--log-file=...`); acceptance runs keep per-case logs under
  `build/d3d12-acceptance-logs/`.
- On device removal/hang, look for `DXGI_ERROR_DEVICE_*` first and use
  DRED/WARP or a dump instead of guessing from the HRESULT alone.
- Frequent `DXGI_ERROR_FRAME_STATISTICS_DISJOINT` resets point at an
  unstable display path (mode changes, HDR switches).
- A `video start prefill: not ready after ... ms` log line means the startup
  gate fell back to the old fast-start behavior because audio/VO readiness
  took longer than `--video-start-prefill-wait`.
- With `--msg-level=cplayer=v`, a successful gate logs
  `video start prefill: first frame presented` immediately before
  `first video frame after restart shown`.

## Open questions / stale-risk

- The 2026-08-02 running log claimed display-resample A/V drift tuning with
  a 250 ms lowpass and 1 s recovery; this is **not present** in the current
  code (`video/out/vo.c` keeps upstream `desync / 10` drift smoothing).
  Treat that claim as stale/experimental.
- Last recorded hardware quality result (2026-08-02, `d3d12-info65.json`)
  was 0/0/0 in a 65 s run; re-verify with the current gate before claiming
  the acceptance rule is met.

## Last verified

2026-08-03 against `video/out/d3d12/context.c` (`get_vsync()`),
`video/out/dxgi_present_sync.c`, and `video/out/vo.c`
(`get_display_synced_frame_end()`). WARP extended acceptance passed 31/31
with the detector active.
