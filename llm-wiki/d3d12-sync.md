# D3D12 sync/timing model

## Summary

`video/out/d3d12/context.c` implements the display-sync feedback for
`--vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12` at
`--d3d12-sync-interval=1` (the only interval used by the acceptance gate).
It predicts display deadlines from fresh DXGI frame statistics on every call
(re-anchored, like the proven D3D11 path) instead of falling back to
`mp_time_ns()` estimates, and reports a skipped vsync only after a present
delay is confirmed by DXGI counters.

## Model (verified 2026-08-03 against `video/out/d3d12/context.c` and
`video/out/dxgi_vsync.c`)

- Refresh-rate estimator (`video/out/dxgi_vsync.c`, shared with D3D11):
  - A new estimate is only seeded from a multi-refresh window (>= 4
    refreshes), never from a single-refresh delta, so one incoherent DXGI
    pair cannot lock the clock (this was the 240 Hz HDR "video too fast"
    root cause).
  - Steady-state samples are folded into a 7/8 EMA only within ±10 % of the
    running estimate; outliers are counted, not applied.
  - After 12 consecutive out-of-band samples the estimate is discarded and
    re-measured, so genuine rate changes (HDR/mode switches) and locked-in
    wrong values always recover.
  - Seeds landing on an integer multiple/fraction (2x, 1/2, ...) of the
    reported rate are rejected up to 3 times (typical DXGI counter
    aliasing), then trusted anyway.
  - Timelines going backwards return -1 (caller resets vsync state); stale
    pairs (one field advanced, the other not) are neutral.
- Deadline prediction: `last_queue_display_time` is re-anchored to the fresh
  `SyncQPCTime + queued * duration` snapshot on every call. There is no
  sequential integrator and no synthetic timeline: mpv's `vsync_samples`
  (and therefore its rate selection and jitter) reflect real presentation
  timing, and the deadline cannot drift from the real presentation sequence.
- Queue-depth fallback (2026-08-04): `GetLastPresentCount` can be stuck
  (constant value) on some driver/swapchain states, which makes
  `queued = submit - (present + sync_refresh - present_refresh)` huge and
  previously silently degraded the deadline to mpv's wall-clock fallback
  (breaking the estimator). Both D3D12 and D3D11 now use the configured
  frame latency (`swapchain-depth`) as the queue depth in that case; the
  deadline stays anchored to the real display grid with only a constant
  phase offset. `dx_submit_count` in perfprofiling exposes the condition.
- Confirmed delays are already reflected in the queue depth
  (`PresentRefreshCount` lagging `SyncRefreshCount`), so no extra deadline
  absorption is needed.
- Late-submission advance: if the submission happened after the predicted
  refresh (`display_qpc < last_submit_qpc`), the deadline advances by the
  smallest whole number of refreshes instead of discarding the continuous
  DXGI timeline.
- Confirmed delay detector (`video/out/dxgi_present_sync.c`, shared with
  D3D11): a skipped vsync is only reported after the queue grows (more
  `GetLastPresentCount` submits than `PresentCount` displays) **and** a later
  sample shows a vblank gap between two actually displayed images
  (`PresentRefreshCount` delta > expected spacing). Intentional frame drops,
  startup/seek queue filling, and catch-up bursts are not reported; the
  detector arms only after 8 consecutive healthy samples.
- While the detector is still arming (startup, after resets), the contexts
  report `skipped_vsyncs = -1` so mpv's generic `vsync_skip_detection`
  covers that phase; once armed, confirmed gaps are reported and
  `skipped_vsyncs = 0` otherwise.
- `base_vsync` drift smoothing (`vsync_drift_smoothing()` in `video/out/vo.c`)
  keeps the core's wake phase aligned to the real presentation sequence even
  when the assumed `vsync_interval` differs slightly from the actual refresh
  rate (e.g. 239.76 vs 240.00 Hz). It runs for explicit-0 backends without
  counting delayed frames; a small interval error cannot accumulate into
  phase glitches that produce occasional mistimed/delayed frames.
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
- The feedback stream is real: deadlines are re-anchored to fresh DXGI
  statistics every call, so mpv's rate selection and skip detection see
  actual presentation timing.

## Decode pipelining (d3d12va) — verified 2026-08-04

- The d3d12va mapper waits on each frame's decode fence before rendering:
  `mapper_map` in `video/out/d3d12/hwdec_d3d12va.c` passes
  `.wait = {frame->sync_ctx.fence, frame->sync_ctx.fence_value}` to
  `pl_d3d12_release_ex`, which issues `ID3D12CommandQueue_Wait` on the
  renderer's DIRECT queue.
- Field verification (2026-08-04, 8K60 AV1 at 144 Hz): in steady state the
  decode fence IS signaled at map time (`decode-behind` fired only once,
  right after a mid-run seek). The steady-state 13-20 ms `draw` per video
  frame is therefore NOT the decode fence. The `acq_us`/`osd_us`/`rnd_us`
  phase columns attributed it to `rnd` (`pl_render_image_mix`); the swapchain
  acquire is small (avg ~1.5 ms) and depth-invariant (2/3/4/6 all show the
  same 13-20 ms render blocks; depth only adds present-queue slack).
- HDR peak detection history (verified 2026-08-04 in the libplacebo fork):
  the original synchronous readback (`update_peak_buf(force=true)` ->
  `pl_buf_copy` + `pl_buf_read`, on D3D12 a blocking fence wait) serialized
  CPU against the previous frame's GPU work (13-19 ms at 8K EWA).
  `allow-delayed-peak-detect=yes` was tried and REVERTED (819b82fdba) for
  quality (dropped unread histograms -> stale peak on transitions).
- Current design (libplacebo 2ffb69e3df, mpv f54d891b03): the histogram is
  recorded by a new `PL_PREPARE_PEAK` phase at the start of each flip's
  prepare work (before POST/PRE), from the raw reference plane of the
  earliest new frame, in a standalone compute dispatch
  (`pl_shader_detect_peak_tex` - the kernel samples the plane texture
  directly; no intermediate FBO, no scratch, no readback). It lands at the
  head of the GPU queue, completes within ~0.5 ms, and is consumed by the
  next POST's non-blocking poll, so the tone map uses the same frame's own
  smoothed peak - zero delay. The fused recording in `pass_scale_main`
  remains as the lazy-fill fallback (cache misses / legacy paths).
- REJECTED: the early pre-deband histogram (69daccc284, removed in
  601cf8af25). Its synchronous flush drained the whole depth-2 queue
  (12-18 ms/frame -> 8K60 collapse), and its full-res scratch churned
  265 MB/frame. The 601cf8af25 design (recording in POST, 1-frame lag) was
  superseded by the PEAK phase because the histogram must be submitted a
  full flip before the tone-map build to be executable in time - the PEAK
  phase is the only placement that achieves the same-frame peak without
  blocking or extra passes.
- `allow-delayed-peak-detect` now only controls whether the tone map shares
  a dispatch with the histogram (FBO indirection); the readback is always
  asynchronous in this build.
- Invariant: the peak readback never blocks the present path; a histogram is
  always consumed or dropped before the next one is recorded (no buffer
  leak); `pl_shader_detect_peak` must appear in the shader dump of the
  tone-map cases (WARP check) - if missing, peak detection is silently
  disabled (static metadata peak).
- `vd-queue-enable=yes` with a bounded sample cap DID eliminate the decode
  fence waits, but it regressed the present stream (~10x more missed vsyncs
  in steady state) and was therefore NOT shipped. It remains available as an
  option for the seek-recovery case.
- Invariant (diagnostic): if a frame's decode fence is not completed at map
  time, perfprofiling records `decode-behind` (rate-limited to 1/s) and the
  render queue stalls. This is the signature of just-in-time decode after
  seeks/resets, not of steady-state playback.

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
- On estimate (re)seed, `D3D12 display sync: measured X Hz (reported Y Hz)`
  is logged; if the measured rate diverges > 5 % from the reported one it is
  a warning (trusting the measured rate).
- Repeated estimator re-measurements (>= 3 within 3 s) log a warning that the
  vsync clock is unstable - this is the variable-refresh-rate signature
  (G-Sync/FreeSync forced by a driver profile even without `ALLOW_TEARING`).
  Fixed-rate display sync is unreliable in VRR; disable VRR for the
  application or use `--d3d12-sync-interval=0`.
- The stats overlay logs `D3D12 sync: nominal X Hz, estimated Y Hz, jitter Z`
  once per second and shows the same line in the OSD, plus the peak GPU pass
  time (budget check: ~4.17 ms at 240 Hz). `estimated-display-fps` is the
  achieved presentation rate of the (real) sample stream; under GPU
  overload/occlusion it can be a few percent below the display rate.
- Every mistimed frame logs `mistimed frame: av_diff ... vsync ... num_vsyncs
  ... drop_repeat ...` (`player/video.c`, verbose), so field logs can tell
  A/V-drift corrections apart from render/decode stalls.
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

- 2026-08-03: the 240 Hz HDR "video too fast" fixes are implemented
  (re-anchored deadlines, robust estimator, unarmed `-1` semantics, nominal
  refresh re-query). They are validated by unit tests + WARP acceptance
  (32/32) + local 144 Hz hardware smoke tests, but **not yet** re-verified on
  the 240 Hz HDR system or with the full 8K AV1 hardware acceptance (the 8K
  clip is on this machine but playback runs with it are on hold by request).
  Field-check with the new diagnostics: the log must show `measured` close
  to `reported` (no > 5 % warn line) and the overlay `estimated` rate must
  stay near the display rate.
- The 2026-08-02 running log claimed display-resample A/V drift tuning with
  a 250 ms lowpass and 1 s recovery; this is **not present** in the current
  code (`video/out/vo.c` keeps upstream `desync / 10` drift smoothing).
  Treat that claim as stale/experimental.
- Last recorded hardware quality result (2026-08-02, `d3d12-info65.json`)
  was 0/0/0 in a 65 s run; re-verify with the current gate before claiming
  the acceptance rule is met.

## Last verified

2026-08-03 against `video/out/d3d12/context.c` (`get_vsync()`),
`video/out/dxgi_vsync.c`, `video/out/dxgi_present_sync.c`, and
`video/out/vo.c` (`get_display_synced_frame_end()`). WARP extended acceptance
passed 32/32 (including the `display-fps-override-mismatch` case); unit tests
`dxgi-vsync` and `dxgi-present-sync` pass; native D3D12/D3D11 smoke runs on
the 144 Hz rig measured 143.962 Hz vs a reported 143.963/143.964 Hz.
