# Handoff: 8K60 HDR playback sync fix (2026-08-04)

Fresh-session starting point for the D3D12/D3D12VA performance work on
`%REPO_ROOT%` (branch `d3d12`).

The earlier shinchiro feature-parity hand-off is archived separately as
`HANDOFF-parity-2026-08-03.md` (that work has since landed: Wave 2 +
fully static release, see `llm-wiki/log/recent.md`).

## Problem

`testvideo/8k60fpshdr.mp4` (AV1 7680x4320, 10-bit, bt.2020/PQ, 59.94 fps,
1.3 GB) on the 144 Hz rig shows mistimed/delayed/dropped frames with the
shipped defaults. GPU and decoder load reportedly stay below max. Same clip
is separately broken on D3D11 (DXGI estimator aliasing to 216 Hz,
catastrophic drops at any depth) - explicitly out of scope per owner
decision.

## Root-cause chain (all evidence in `%USERPROFILE%\mpv\perfprofiling\`)

1. **One 13-20 ms `draw` per video frame (~60/s), vsync-quantized (~2/2.8
   vsyncs), invariant to swapchain depth 2/3/4/6.** The VO thread runs
   ~100 % busy; the present queue starves at depth 2 (periodic 2x
   present-interval outliers -> vo-delayed -> A/V drops).
2. **Draw-phase instrumentation (`acq_us`/`osd_us`/`rnd_us` columns, commit
   25065276fc) attributed the stall to `rnd` = `pl_render_image_mix`; the
   swapchain acquire is small.** Depth 6 only adds present-queue slack
   (lqdt_lead grows; counters go 1/2/1) - the stall is upstream.
3. **Decode fence ruled out:** `decode-behind` diagnostic (commit 9e05277268)
   fired exactly once, after a seek. `vd-queue-enable=yes` was tried and
   REVERTED: it regressed steady state ~10x (missed-vsync rate 0.13/s ->
   1.4/s).
4. **Root cause: synchronous HDR peak-detection readback.** The shipped
   defaults have `allow-delayed-peak-detect=no` (current-frame peak).
   `pl_shader_detect_peak` -> `update_peak_buf(force=true)` ->
   `pl_buf_copy` + `pl_buf_read` ran on every fresh HDR frame. On D3D12,
   `pl_d3d12_buf_read` submits a copy list *behind everything queued* and
   waits on its fence, so the CPU blocked for the previous frame's remaining
   GPU work (13-19 ms at 8K EWA) - the pipeline is CPU-GPU serialized, which
   is why GPU load reads low.
5. **Delayed peak detection (`allow-delayed-peak-detect=yes`) was tried and
   REVERTED** (commit 819b82fdba): it measurably degrades HDR quality (the
   delayed path drops unread histograms -> stale peak on transitions).
6. **Fork fix (libplacebo `9cba1f598e`, still in place):** the histogram is
   now recorded before the scaler (all scale directions; measures the
   debanded source image, which the upscale path already did) and consumed
   by new `pl_peak_detect_flush()` right after that dispatch is submitted,
   so the readback only waits for the histogram's own dispatch. `rnd` p95
   dropped 13 -> 8 ms in the field run, but the session got WORSE
   (22/407/28) because of #7.
7. **`GetLastPresentCount` can be stuck at a constant (observed: 1 for a
   whole session while `present_count` advanced to thousands).** The D3D12
   deadline formula `queued = submit - (present + sync_refresh -
   present_refresh)` then computes ~ -5000, hits the sane-range guard, and
   silently falls back to mpv's wall-clock deadline - the estimator chases
   the render cadence instead of the display grid, and any render jitter
   (e.g. the fork's mid-frame flush) produces the recurring ~1 Hz
   av_diff/drop cycle.
8. **Deadline fallback fix (commit 4b5beb8d57, in place, NOT yet
   field-validated):** both D3D12 and D3D11 contexts now use the configured
   frame latency (`swapchain-depth`) as the queue depth when the computed
   depth is out of the sane range, keeping the deadline anchored to the
   fresh SyncQPCTime (real display grid) with a constant phase offset.
   Rate-limited verbose log when the fallback engages.

## Current state

- mpv repo (`d3d12` branch) commits, newest first:
  - `4b5beb8d57` d3d12/d3d11: deadline fallback when GetLastPresentCount is stuck
  - `d0564d5b98` wiki: peak-histogram flush fix + native HDR notes
  - `819b82fdba` revert delayed peak detection (quality)
  - `25065276fc` perfprofiling: acq/osd/rnd draw phases; revert vd-queue
  - `9e05277268` d3d12va: decode-behind diagnostic + vd-queue (config later reverted)
- libplacebo fork (nested repo `subprojects/libplacebo`, branch `d3d12`):
  `9cba1f598e` renderer: flush peak histogram right after its dispatch.
- Binaries built (`build/mpv.exe`, `build/mpv.com`) and installed to
  `%USERPROFILE%\mpv\` (hash-verified).
- Shipped defaults (`etc/mpv-d3d12.conf`, validated by
  `TOOLS/d3d12-acceptance.py` manifest): `swapchain-depth=3`,
  `allow-delayed-peak-detect=no`, **no** `vd-queue-*`.
- User's installed config (`%USERPROFILE%\mpv\mpv\mpv.conf`):
  `swapchain-depth=2` (owner's choice), `allow-delayed-peak-detect=no`.
- Working trees clean; nothing pushed to any remote.

## What the next session must validate (owner tests manually)

1. Play the 8K clip at depth 2 with the current binaries. Expected profile
   if the fix holds: `rnd` p95 ~6-8 ms, `draw` p95 ~8-10 ms,
   `est_interval` locked ~6945 us, `jitter` < 0.05, counters 0/0/0 after
   the startup transient, and **`dx_submit_count` either advancing or the
   deadline fallback engaged** (stuck at 1 is OK now - that is the fallback
   path; the 1/s verbose log "GetLastPresentCount unreliable" confirms it).
2. A/B: depth 2 vs depth 3; optionally revert fork commit `9cba1f598e` to
   isolate the fork fix's contribution.
3. Confirm HDR/tone-mapping quality is unchanged (synchronous peak,
   source-domain histogram - same percentile/smoothing).
4. Native HDR: peak detection is skipped entirely (no tone map), so the
   readback sync never existed there; verify `hdr10-output`/`scrgb-output`
   paths stay clean.
5. Once manual results are good, run the official gates: WARP extended
   acceptance (`TOOLS/d3d12-acceptance.py --mpv
   build/mpv.com --mode warp --extended --timeout 180 --output
   build/d3d12-acceptance.json`), then full hardware acceptance with
   `--input av1=testvideo/8k60fpshdr.mp4 --benchmark-seconds 60
   --warmup-seconds 5`, then `meson test -C build -t 2`, then the release
   gate (`python build-release.py --acceptance` or the workflow).

## Open questions

- Why is `GetLastPresentCount` sometimes stuck at 1 (sessions
  02-22/02-23/03-01) and sometimes advancing (00-24/00-25/01-49/01-54)?
  Correlates with the vd-queue era but causality unproven; the fallback
  makes it moot, but pinning the driver/swapchain condition would be good.
- Does the fork fix + deadline fallback actually achieve 0/0/0 at depth 2?
- Native HDR behavior on a real HDR display is untested (current display is
  SDR).

## Files touched

- mpv: `video/out/d3d12/context.c`, `video/out/d3d11/context.c`,
  `video/out/vo_gpu_next.c`, `video/out/perfprofiling.{c,h}`,
  `video/out/perfprofiling_internal.h`, `video/out/perfprofiling_writer.c`,
  `video/out/d3d12/hwdec_d3d12va.c`, `etc/mpv-d3d12.conf`,
  `TOOLS/d3d12-acceptance.py`, `DOCS/d3d12.md`, `llm-wiki/*`, `HANDOFF.md`.
- libplacebo fork: `src/renderer.c`, `src/shaders/colorspace.c`,
  `src/include/libplacebo/shaders/colorspace.h`.

## Key invariants (do not break)

- Native path: `--vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12
  --d3d12-sync-interval=1 --hwdec=d3d12va`, zero-copy D3D12VA.
- `allow-delayed-peak-detect=no` is a QUALITY requirement (owner-verified).
- No sleeps/polling/timing bandaids in the sync path; single DIRECT queue.
- Performance profiling must stay capable of attributing stalls
  (acq/osd/rnd phases, decode-behind, dx_submit_count).
- Test windows open on the working desktop with forced foreground/focus
  (no virtual-desktop relocation or focus suppression - that machinery was
  removed as unreliable); no hand-passed `--window-minimized=yes` (the
  lifecycle case drives its own real minimize/restore transition).
