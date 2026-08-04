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
   dropped 13 -> 8 ms in the field run, but the depth-2 sessions still got
   WORSE (22/407/28 and later 185/9528/189) - see #7.
7. **CORRECTED (2026-08-04): "GetLastPresentCount stuck" was a profiling
   artifact, not a real failure.** The `frames.tsv` writer had a header/row
   mismatch plus int-vs-double printf bugs; the columns previously read as
   `dx_submit_count`/`dx_present_count` were actually `dx_relocks` (0/1,
   mostly 1) and `dx_phase_us` (1..6942). Re-analyzed with the real layout,
   `dx_submit_count` (= GetLastPresentCount) RAMPED in all 17 sessions -
   it was never stuck, and the deadline formula `queued = submit -
   (present + sync_refresh - present_refresh)` stayed ~2 throughout (the
   refresh counters are cumulative adapter counters and nearly cancel).
8. **Deadline fallback (commit 4b5beb8d57) is a defensive guard that never
   fires in practice** (no session ever left the sane range). Keep it; its
   motivation is superseded. The REAL remaining 8K60 issue is depth-2
   present-queue starvation: the fresh-frame pipeline renders 11.6 ms avg /
   12.15 ms p95 (vsync ratio 2.34), and depth 2 starves on the bursts
   (est drifts to 7.1-9.3 ms, jitter 0.22-0.80, VO 116-138 fps) while
   depth 3 holds (0/0/0 after warmup, est ~6988, jitter 0.028). The 4K120
   clip at depth 2 is clean, so depth 2 is fine for lighter content.

## Current state

- mpv repo (`d3d12` branch) commits, newest first:
  - `be001bf0bc` harness: virtual-desktop machinery removed; forced foreground/focus
  - *(pending)* perfprofiling writer: frames.tsv column/type fix (est/jitter/delayed/more_frames)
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
- Working trees clean except the pending writer fix; nothing pushed to any remote.

## Validation status (automated runs 2026-08-04, fallback build, shipped defaults)

- WARP extended: 32/32 PASS (with the old virtual-desktop wrapper).
- Full hardware 8K60 (depth 3, shipped defaults): 26/26 functional PASS,
  baseline PASS, **quality PASS (0/0/0 after 5 s warmup, GPU p95 72.8 % of
  budget, est_interval ~6988 us, jitter avg 0.028)**; `benchmark-av1-startup`
  FAIL (3 drops / 2 delayed / 1 mistimed in the first ~1.1 s - initial
  A/V-lock + pipeline-fill transient; every counter event in all three
  profiles occurs < 1.1 s, steady state is clean).
- Depth-2 A/B (harness `--swapchain-depth=2`): baseline 92/117/96, quality
  184/107/185 (display-resample never locked), startup 7/5/4 - same
  signature as all manual depth-2 field sessions. **Depth 2 does NOT hold
  8K60 HDR on this rig; depth 3 (shipped default) does.**
- User's manual depth-2 runs at 03:28/03:29 with the fallback build confirm
  the same depth-2 signature (92/1502/98, 53/974/58).

## What remains (owner decides; user tests manually)

1. HDR/tone-mapping quality check (synchronous peak, source-domain
   histogram - unchanged by the fork fix; visual confirmation).
2. Native HDR (`hdr10-output`/`scrgb-output`) on a real HDR display - still
   untested (current display is SDR).
3. Startup-benchmark decision: the strict 0/0/0-without-warmup profile
   catches the ~1.1 s initial transient; options are widening the mistimed
   exclusion, warming the profile, or root-causing the initial A/V lock.
4. Official gates still open: `meson test -C build -t 2`, then the release
   gate (`python build-release.py --acceptance` or the workflow) - note
   acceptance now runs `TOOLS/d3d12-acceptance.py` directly (no wrapper).

## Open questions

- RESOLVED: GetLastPresentCount was never stuck (TSV artifact); the
  fallback is a never-firing defensive guard.
- RESOLVED: 0/0/0 at depth 2 is NOT achieved for 8K60 (depth 3 required);
  the 4K120 clip is clean at depth 2.
- Native HDR behavior on a real HDR display is untested (current display is
  SDR).
- Startup benchmark transient: pre-existing (no hardware baseline existed
  before this session) - root cause is the initial A/V lock + 8K pipeline
  fill, not the sync-path changes.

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
