# HDR peak detection and tone mapping stability

For the independently reproduced linear-HDR EWA anti-ringing defect and its
GPU correction, see [scaling quality](scaling-quality.md). Corrupted scaler
pixels can precede tone mapping even while peak detection is stable.

## Summary

How the detected HDR peak reaches the tone curve, and what keeps it from
producing visible brightness fluctuations. Three mechanisms, all in
`subprojects/libplacebo/src/shaders/colorspace.c`:

1. **Prime on reset** - the first measurement after a reset is consumed
   synchronously, so the first displayed frame is already mapped from its own
   peak instead of from static metadata.
2. **Rate-limited integration** - between scene cuts the detected values may
   only move at a bounded wall-clock rate, with a dead zone below the visible
   threshold.
3. **Spatially confirmed scene cuts** - the only place where the values may
   jump. Confirmed against a brightness-invariant spatial signature, so
   flashes, explosions and fades are smoothed instead of snapped.

## Data flow

- `pl_shader_detect_peak` records a per-frame histogram plus reduction
  counters into an SSBO (`struct peak_buf_data`). The normal path
  (`hdr_record_peak_next`) records it from the source planes while PRE owns the
  frame's single source acquire, one flip ahead of POST. `PL_PREPARE_PEAK`
  exposes the same dispatch for legacy callers, while `hdr_update_peak` remains
  the fused lazy-fill fallback. See `d3d12-sync.md`.
- **Both paths must measure the same signal (fixed 2026-12-23).** The early
  kernel used to histogram the raw code values of the luma plane: no
  `pl_color_repr` decode, no mastering-gamut conversion, no max(R, G, B). For
  limited range PQ, which is practically all HDR10 video, 1000 nits measured as
  656 nits, black was counted as non-black (halving the average of letterboxed
  content), and saturated highlights were underestimated. It now samples all
  planes inside `image->crop` (via a dynamic `peak_origin` uniform, excluding
  decoder alignment padding such as 1088-tall 1080p hardware surfaces), runs
  `pl_shader_decode_color_ex` and then the ordinary `pl_shader_detect_peak`.
  Sources whose decode needs more than that (Dolby Vision, XYZ, BT.2020-C,
  image LUT/ICC, pre-tone-map user hooks including `--video-range-conversion`
  at `PL_HOOK_RGB`, non-normal samplers, planes flipped differently) use the
  fused path. `pl_early_peak_tests()` in libplacebo's `src/tests/gpu_tests.c`
  compares the paths for full/limited range, neutral and saturated colors with
  black bars, padded crops, and pre-peak `MAINPRESUB` hooks.
  Expect different on-screen brightness than before for HDR10 content: the
  peak is higher (correct), so highlights are compressed instead of clipped.
- `peak_buf_poll_update()` reads the buffer back once the GPU is done and
  integrates the measurement into the smoothed state (`obj->peak.avg_pq` /
  `max_pq`).
- `pl_get_detected_hdr_metadata()` hands the state to
  `pl_shader_color_map_ex()`, which overrides `src.hdr` with it. `input_max`
  sets the tone curve's compression, `input_avg` its knee
  (`st2094_pick_knee()` in `tone_mapping.c`), so **both values are brightness
  on screen** - any movement of them is visible.
- mpv mirrors the same state into `video-out-params/max-pq-y` and `avg-pq-y`
  (`pl_renderer_get_hdr_metadata` in `vo_gpu_next.c`), which is what the
  acceptance case samples.

## Arming and pipelined FIFO: never consume an undispatched histogram

`obj->peak.buf` holds the currently recording (not yet dispatched) histogram
buffer, while `obj->peak.pending[PEAK_MAX_PENDING]` (4-slot FIFO) holds
already-dispatched in-flight buffers. Splitting recording from pending ensures
that a newly recorded frame on a pipelined swapchain (depth 2–4) never destroys
an earlier frame's still-in-flight histogram and never polls an undispatched
buffer. Each buffer is polled when it is armed, as D3D12 only starts the copy for the
CPU then, and if the FIFO is full the newest one is dropped. Until 2026-12-30 only the
head was polled and dropped: with more than one frame of GPU delay, no histogram ever
arrived and the peak froze (`delayed_peak_test()`, delays of 1 to 6 frames).
Promotion from `buf` to `pending[]` (`peak_arm_buf`) happens in:

- after the early `pl_dispatch_compute` (`hdr_record_peak_next`),
- in `pass_peak_flush()` — either before tone mapping when `need_peak_fbo`
  forced an `img_tex()` dispatch, or right after `pass_output_target()` /
  `pl_dispatch_finish()` when `allow_delayed=yes` kept the shader fused,
- at the top of `pl_shader_detect_peak()` for a buffer left over from an earlier
  recording by callers that omit `pl_peak_detect_flush()`.

## Prime on reset

`pl_renderer_flush_cache()` drops the detected peak, and mpv calls it on every
seek/source change (`want_reset`). The frames rendered before the first
histogram lands would otherwise be tone mapped from static metadata (e.g. a
1000 nit MaxCLL) and then snap to the measured peak - the seek/startup
brightness jump.

`peak_buf_poll_update()` therefore waits (`pl_buf_poll(..., UINT64_MAX)`)
when the state is empty. Measured on the 8K60 HDR fixture: **6-17 ms, once per
reset**, on a dispatch that was already submitted. `prime_waited` bounds it to
one wait per reset so a silent measurement failure cannot turn into a
per-frame stall.

Option changes must *not* trigger this: `pl_renderer_flush_frames()` (new)
drops the frame cache but keeps the peak, and `vo_gpu_next.c` uses it for the
`update_render_options` path (`p->flush_peak` distinguishes the two).

## Temporal model (`peak_state_update`)

| Situation | Behavior |
| --- | --- |
| No state (after reset) | adopt the measurement directly, log `Peak detection primed` |
| Vanilla defaults (`rise_rate == 0 && fall_rate == 0 && scene_cut_spatial == 0`) | upstream libplacebo IIR + `pl_smoothstep(scene_threshold_low, scene_threshold_high, delta)` hysteresis |
| Brightness jump > `scene_threshold_high` **and** spatial distance > `scene_cut_spatial` **and** no refractory hold | snap, log `Peak detection scene cut`, arm a 0.2 s hold |
| Everything else | IIR step (`smoothing_period`), scaled to zero inside the `scene_threshold_low` dead zone, clamped to `rise_rate`/`fall_rate` per second |

- The rate limits are wall-clock (`pl_clock_now()` between measurements,
  clamped to [1 ms, 1 s]), so behavior does not depend on the source frame
  rate. This is what makes any source-side modulation - strobes, fire, water
  sparkle - unable to move the tone curve fast enough to be seen, regardless of
  its amplitude.
- Asymmetric by design (rise 25, fall 10 %PQ/s): tracking a new highlight late
  only clips it briefly, releasing a peak early brightens the whole image.
- Reported values (`max_pq_y`, `avg_pq_y`, `scene_avg`, `scene_max`) are
  quantized to 1/1024 PQ (`quantize_pq`). Below the visible threshold, but it
  keeps `pl_tone_map_params_equal()` true across frames, so the tone-mapping
  LUT is not rebuilt and re-uploaded every frame. Values below one step pass
  through unchanged (`PL_COLOR_HDR_BLACK` must stay nonzero, as zero reads
  downstream as "no dynamic metadata").

## Spatial scene cut signature

Each work group adds its own mean PQ (including black pixels) to one cell of an
8x8 grid (`frame_blocks` / `frame_block_wgs`, two extra global atomics per work
group). The CPU normalizes by the frame's mean and mean absolute deviation, so
the signature describes *where* the light is, not how much of it there is; the
distance is the mean absolute difference against the previous measured frame.

Measured on `testvideo/8k60fpshdr.mp4` (1188 measurements, 20 s):

| | distance |
| --- | --- |
| within a shot | p50 0.006, p90 0.013, p99 0.032, max ~0.10 |
| real scene cuts (4) | 0.56, 0.99, 1.18, 1.21 |

The default threshold 0.35 sits in the empty gap between the two populations.
A flash or fade scales every block equally, so the normalized signature does
not change and the jump is smoothed rather than snapped. Blocks with no work
group (images below 128 px in a dimension) disable the signature, which falls
back to the brightness-only criterion.

## Options

Values, split by where they live: `etc/mpv-d3d12.conf` is shipped (guarded by
the acceptance manifest `SHIPPED_DEFAULT_EXPECTED`), while the compiled
defaults stay vanilla-neutral in code (guarded by `VANILLA_DEFAULT_EXPECTED`,
so `--no-config` behaves like vanilla mpv). The fork's own options are
therefore `0` (disabled) in code and only the shipped file enables them; never
document a shipped value as a compiled default.

| Option | Shipped | Compiled | Meaning |
| --- | --- | --- | --- |
| `--hdr-peak-percentile` | 99.995 | 0 | histogram percentile taken as the peak |
| `--hdr-peak-decay-rate` | 20 | 20 | IIR time constant, in frames |
| `--hdr-scene-threshold-low` | 1.0 | 1 | dead zone (%PQ) |
| `--hdr-scene-threshold-high` | 3.0 | 3 | brightness precondition for a cut (%PQ) |
| `--hdr-peak-rise-rate` | 25 | 0 | max upward rate (%PQ per second, 0 = off) |
| `--hdr-peak-fall-rate` | 10 | 0 | max downward rate (%PQ per second, 0 = off) |
| `--hdr-scene-cut-spatial` | 0.35 | 0 | spatial confirmation for a cut (0 = off) |
| `--hdr-contrast-recovery` | 0.1 | 0 | contrast recovery strength |
| `--allow-delayed-peak-detect` | no | no | see `d3d12-sync.md` |

## Diagnostics

At `--msg-level=vo/gpu-next/d3d12=debug`:

- `Peak detection: waited N ms for the first histogram` - a prime happened
  (once per reset; more often means something resets the peak repeatedly).
- `Peak detection primed: avg X, max Y (PQ)`
- `Peak detection scene cut: ... spatial Z` - Z below ~0.35 appearing here
  would mean the spatial gate is disabled or mis-scaled.

At `trace`: `Peak measurement: ... -> state avg/max` per measured frame -
measurement, spatial distance, dt and the resulting state, i.e. everything
needed to plot the trajectory.

Failure modes:

- Peak frozen while playback continues: measurements are not being consumed.
  Check that the trace line appears per frame; an exact seek on the 8K fixture
  can also stall decoding long enough that no new frames arrive at all.
- `Peak detection buffer not yet ready, dropping` (TRACE): a histogram read
  back empty. With arming in place this should not happen.

## Regression coverage

`TOOLS/d3d12-acceptance.py`:

- `hdr-peak-reset-stability` (hardware only) drives `TOOLS/lua/d3d12-hdr-peak.lua`:
  four keyframe seeks, sampling `video-out-params/avg-pq-y`/`max-pq-y` every
  50 ms. `check_hdr_peak_stability()` asserts one prime per reset, a bounded
  number of scene cuts, and that no sample interval moves the peak faster than
  the configured rate except at a logged prime/cut. Verified to fail when run
  with `--hdr-peak-rise-rate=0 --hdr-peak-fall-rate=0 --hdr-scene-cut-spatial=0
  --hdr-peak-decay-rate=0` (12 violations against a budget of 7, including a
  0.672 -> 0.714 -> 0.672 pump inside 100 ms).
- Use **keyframe** seeks in scripted cases: an exact seek on the 8K AV1 fixture
  decodes the whole GOP and can take longer than the dwell, leaving the segment
  with no frames to measure.
- `hdr-early-peak-detect` covers the early dispatch itself.

## Open questions / stale risk

- `scene_cut_spatial = 0.35` is calibrated on one fixture. Content with heavy
  global motion (fast pans) has not been measured; if false cuts show up there,
  the gap between the populations is large enough to raise the threshold.
- The prime wait is 6-17 ms on the 8K fixture. On slower GPUs or larger
  sources it scales with the histogram dispatch; it is bounded by one compute
  pass, but it is a real per-seek stall.
- `SIG_CUT_HOLD` (0.2 s) is a fixed constant, not an option.

## Last verified

2026-12-30: FIFO behavior with a delayed GPU, by the libplacebo test on WARP.
2026-08-29: PRE/POST peak-dispatch ownership source-verified and incremental
mpv build green; manual hardware validation is pending. Runtime baseline from
2026-08-05: full hardware acceptance 35/35 (`--mode full --extended
--no-benchmarks`, 8K60 HDR fixture), `meson test -C build -t 2` green except
three pre-existing libxml2 shell tests (exit 127, no POSIX shell). Two 20 s
smoke runs against the pre-change binary showed no steady-state regression
(rnd avg 361-372 us vs 452 us baseline, p95 250 us both; the ~400 ms
first-frame spike is pre-existing startup work).
