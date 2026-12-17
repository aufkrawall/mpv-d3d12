# Scaling quality and HDR anti-ringing

## Summary

The 2026-11-13 audit reproduced an EWA anti-ringing defect on the physical
D3D12 GPU, including the full libplacebo HDR renderer. Linear-light samples
outside [0,1] reversed the soft lower bound and could overflow its 32nd-power
weights. This added false detail and raised brightness during downscaling.
The shader now normalizes the anti-ringing calculation to the actual local
range when needed, then restores its bounds to the original signal units.

This fixes a demonstrated HDR/signed-RGB defect; it does not establish that
every reported SDR crawling artifact has the same cause. Playback and GPU
frame-budget acceptance remain manual and were not run during this task.

## Source anchors and invariants

- `video/out/vo_gpu_next.c:update_render_options`: `correct-downscaling`
  maps to the inverse of `skip_anti_aliasing`; scale, dscale and cscale map
  to libplacebo filter configurations. No CPU image scaler is involved.
- `subprojects/libplacebo/src/shaders/sampling.c:pl_shader_sample_polar`:
  widens the kernel by the larger inverse axis ratio when anti-aliasing is
  enabled. This differs from the legacy VO's documented anamorphic limitation.
- `sampling.c:polar_antiring`, `polar_antiring_normalize`: the original soft
  extrema are valid for normalized samples. Track an envelope initially
  [0,1] while sampling the positive lobe. Only if it expands, recompute that
  lobe's anti-ringing weights in the envelope's normalized coordinates.
  Convert the soft bounds back before constraining the filtered color.
- Normalized SDR keeps the original weights and does not resample the lobe.
  With anti-ringing disabled, none of the range tracking/recovery is emitted.
  The additional HDR work stays inside the same GPU shader: no extra render
  target, GPU dispatch, pixel readback, CPU pixel processing, metadata-driven
  normalization, or source precision reduction.
- `sampling.c:pl_shader_sample_ortho2` disables anti-ringing for downscaling;
  separable Lanczos/Spline36 do not exercise this EWA defect.
- `subprojects/libplacebo/src/renderer.c:pass_scale_main` uses linear HDR
  scaling with floating-point FBOs. The manual now restricts the no-HDR-effect
  statement to the legacy VO and distinguishes its anamorphic widening policy.
- `renderer.c:dispatch_sampler` splits large polar reductions at a radius
  bound of 15 (about 4.6x per stage for ordinary EWA Lanczos). The correction
  applies independently to every stage.

## Reproduction and verification

`test/gpu_scaling.c` / Meson test `gpu-scaling` is an offscreen shader test,
not an mpv playback or acceptance run. Default uses WARP for repeatability;
`build/test/gpu-scaling.exe --hardware` requires the physical GPU. Both must
be run from the project toolchain shell, and only when the task calls for
this focused regression check. Neither creates a window or a swapchain.

The incremental mpv build, `meson test -C build --no-rebuild -v gpu-scaling`
and the hardware invocation passed on 2026-11-13. The shader correction is
libplacebo commit `c4e0e5547e`; the integration regression is mpv commit
`b5cb77b5be`. These are local commits; no remote publication was requested.

The isolated sampler test uses 128x128 float textures, reduced to 25x25,
with `ewa_lanczos`, anti-ringing 0/0.6 and compute/fragment dispatch. Its
diagonal sinusoid is `offset + amplitude*cos(2*pi*0.24*(x+y))`, well beyond
the output passband. It covers normalized SDR, HDR 2..8 and 0..16, signed
RGB, constant HDR and black. Interior output must stay finite and agree
with the anti-ringing-disabled reference; boundary padding is excluded.

The renderer test encodes the 2..8 linear pattern as PQ, declares HDR10 with
a 10000-nit maximum, and renders to the same HDR space. It checks both
128->32 single-pass and 128->25 split reductions, all RGB channels and alpha.
An SDR linear pattern exercises the same renderer reductions. These tests
do not include decoding, presentation, tone compression or display hardware.

Physical-GPU audit results (linear units, 203 nits per unit):

| Case | Before | After |
| --- | --- | --- |
| Full HDR renderer, EWA/AR 0.6, 128->25 | mean 6.6934, spatial RMS 0.06298 | mean 4.9961, RMS 0.000125 |
| Same renderer with AR disabled (reference) | mean 4.9962 | mean 4.9962 |
| Isolated 0..16 pattern, fragment/AR 0.6 | 52/225 interior pixels non-finite | 0/225 |
| Checked normalized SDR sampler summaries | baseline | identical |

The slight difference from the ideal mean 5 in the full renderer includes
its normal half-float intermediate rounding. A successful renderer return
and zero `pl_renderer_get_errors` did not detect the original bad pixels.

## Settings and follow-ups

- Keep `correct-downscaling=yes`, floating-point intermediates and linear
  downscaling. Disabling filter widening or reducing precision is not a fix.
- `dscale-blur=0.981251` is the sharpened-Jinc coefficient, rather than an
  anti-aliasing improvement. Compare 1.0 for strong reduction; its effect is
  content/frequency dependent, not a universal quality ordering. No shipped
  defaults were changed by this audit.
- Separable `dscale=lanczos` or `spline36` are GPU alternatives worth comparing
  for strong reduction, not demonstrated universal replacements for Jinc.
  Keep blur 1 and antiring 0 when comparing them. Output quality and GPU
  timing need separate evidence; this audit did not benchmark them.
- `renderer.c:get_feature_map` builds HDR contrast recovery after main scaling;
  it restores local contrast, not detail already lost to clipping/aliasing.
  Keep the current 0.1 strength until scaler behavior is stable. Raising it
  can accentuate halos and moving high-frequency detail.
- To isolate remaining SDR crawl manually, compare a paused/static pattern,
  temporal dithering, and interpolation separately. Managed VRR suppresses
  interpolation while engaged; frame synthesis is a distinct artifact source.
- `dither-depth=10` is only appropriate for a matching output signal;
  `auto` follows output depth. Dithering does not repair spatial aliasing.
- The D3D12 dynamic EWA path gives up the specialized path's gather/shared
  tile optimizations. See `renderer-resize.md` before changing it: compile
  stability matters, and GPU performance improvements require manual timing.
- Remaining validation: moving SDR/HDR real clips, HDR-to-SDR tone compression,
  other GPU vendors/backends, and GPU P95 with the local-range correction.

Last verified: 2026-11-13 against local mpv/libplacebo d3d12 sources and
offscreen hardware readbacks. No claim of measured performance improvement.
