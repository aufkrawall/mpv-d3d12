# Display color detection and output precision

## Summary

How mpv/D3D12 decides and reports the display's bit depth and transfer function,
and how the stats overlay "Display:" section maps to it:

- `stats.lua` prints `video-target-params` (Format/Primaries/Transfer) under
  "Display:". Format = the actual swapchain backbuffer format name, Primaries
  and Transfer = the renderer's final target color space.
- Swapchain format: `--d3d12-output-format` (explicit) or auto. Auto now
  follows the desktop bit depth (see below), mirroring the legacy D3D11 auto
  path (`query_output_format_and_colorspace` in `d3d11_helpers.c`).
- Transfer: for SDR the swapchain itself reports `pl_color_space_srgb`
  (`output_color_space()` in the libplacebo D3D12 swapchain). The stats line
  shows the *final target* transfer after mpv's SDR gamma policy and/or the
  loaded ICC profile.

## Bit depth

- mpv detects the desktop depth via `DXGI_OUTPUT_DESC1.BitsPerColor`
  (`mp_dxgi_output_desc_from_hwnd`) and logs it in `update_windows_output`
  ("Windows HDR auto-detect: ... 10-bit, DXGI color space N, SDR white ...").
- `video/out/d3d12/context.c` `auto_output_color_bits()`: with
  `--d3d12-output-format=auto` and no transparency/composition, a >8-bit
  desktop requests `pl_d3d12_swapchain_params.color_bits = 10`. libplacebo
  `pick_format()` then selects `R10G10B10A2_UNORM` (still verifying the D3D12
  device supports it for display; otherwise falls back to `R8G8B8A8_UNORM`).
- Effect: on a 10-bit desktop (NVIDIA/AMD "10 bpc") the stats show
  `rgb10a2`, DWM composites a true 10-bit surface, and dithering targets
  10 bits (`color_depth()` = min(monitor, swapchain) = 10; shipped
  `dither-depth=10` is no longer silently downgraded to 8).
- Explicit `--d3d12-output-format` always overrides auto. HDR/PQ hints still
  select RGB10A2 independently of the auto path. Alpha/transparency and
  composition mode stay 8-bit.

## Transfer / gamma

- SDR DXGI color space `RGB_FULL_G22_NONE_P709` maps to sRGB
  (`mp_dxgi_desc_to_color_space` / `output_color_space`), i.e. the swapchain
  already assumes sRGB. What the stats show afterwards is mpv's SDR policy:
  - `--sdr-adjust-gamma=auto` renders SDR as-is (target transfer = source
    transfer: `bt.1886`/`gamma2.2` for typical SDR content).
  - `--treat-srgb-as-power22=auto` approximates the sRGB EOTF as pure 2.2 for
    output. With `--sdr-adjust-gamma=yes --treat-srgb-as-power22=no` the
    stats report `srgb` (true piecewise target) without any ICC profile.
- ICC profiles: `--icc-profile-auto` (shipped default) loads the display's
  associated profile via `GetICMProfileW` (`VOCTRL_GET_ICC_PROFILE`,
  `video/out/w32_common.c`). libplacebo then maps the output through the
  profile's exact TRC/primaries (3DLUT) and the stats Transfer shows `srgb`
  for an sRGB-TRC profile. Cost: one extra `pl_icc_encode` (3DLUT) pass in
  the present pipeline (~0.3 ms p95 at 8K in the 2026-08-04 manual run).
- **The ICC target overrides mpv's SDR gamma policy on the target side.**
  `pass_fix_frames` (libplacebo `src/renderer.c`) forces
  `target->color.transfer = icc->csp.transfer`, and `pass_output_target`
  then encodes from linear light through `pl_icc_encode`. mpv's
  `--sdr-adjust-gamma` block, which pins the *target* transfer to the
  source's, is therefore dead code whenever a profile is loaded.
  Consequence before 2026-08-05: bt.1886-tagged video on a piecewise-sRGB
  calibrated display was reproduced exactly per bt.1886, i.e. ~9 % darker
  mid-tones than the same clip without a profile.
- Fix (2026-08-05, `icc_sdr_transfer()` in `vo_gpu_next.c`): when the policy
  says render as-is, the *source* transfer is reinterpreted as the profile's
  detected TRC instead. Decode(T_icc) -> `pl_icc_encode` round-trips the tone
  curve, so only the profile's gamut/grayscale calibration remains. Applied
  in the draw mix loop, `prepare_frames_ahead` (must match, the result is
  cached under the frame signature), window-mode screenshots, and to overlays
  that inherit the video color space. Guards, both sides whitelisted: only
  bt.1886/gamma2.2/srgb *sources*, and only srgb/gamma2.2/gamma2.4/bt.1886
  *profile* TRCs. An HDR source, an HDR profile, a profile TRC outside that
  range (DCI 2.6, 1.8, ST428, linear) or one matching no known transfer at
  all (`icc->csp.transfer == 0`) all keep the colorimetric conversion - a
  display deliberately calibrated to 2.6 is not the ambiguous desktop case
  this is about, and passing through to it would be worse than converting.
  `--sdr-adjust-gamma=yes` (or an explicit `--target-trc`) restores the
  colorimetric conversion. Measured on a 320x180 window screenshot of
  `H:\forti\forti1.mkv`: no-ICC mean RGB 73.4/106.0/114.4, ICC as-is
  73.6/105.5/113.4, ICC adjusted 66.0/97.6/105.9.
- `fp->src_trc` (frame_priv) keeps the mapped transfer so the per-draw
  reinterpretation is idempotent and reverts when the profile is unloaded.
  `update_icc()` sets `flush_cache` on a signature change, because cached
  frames were rendered with the previous mapping.
- msovideo_srgb / novideo_srgb: install an ICC profile with an `MHC2` tag
  driving a hardware LUT (display physically clamped to sRGB) and associate
  it with the monitor via WCS APIs. The "Report sRGB gamma" checkbox rewrites
  the profile's TRC tags to the sRGB piecewise EOTF - that is what mpv
  consumes through `--icc-profile-auto`. Verified on the DELL G3223Q profile
  (4096-sample curve, 0.2142 at input 0.5 = sRGB EOTF, not 2.2/2.4).

## ACM (Automatic Color Management)

- With ACM **off** (current machine: `AutoColorManagementEnabled = 0` under
  `HKLM\...\GraphicsDrivers\MonitorDataStore\<monitor>\`), mpv's own ICC path
  is the correct mechanism.
- With ACM **on**, Windows applies the display profile to the whole desktop;
  mpv must NOT load the profile itself (double transform). There is no clean
  per-display API for the ACM state - only the undocumented
  `MonitorDataStore` registry keys - so the caveat is documented in
  `etc/mpv-d3d12.conf` instead of guessed via registry heuristics. Do not add
  fragile registry mapping code for this.

## Diagnostics / failure modes

- Stats "Format: rgba8" on a 10-bit desktop = stale auto-selection (the
  pre-2026-08-04 behavior; fixed).
- Stats "Transfer: gamma2.2/bt.1886" while the display is piecewise sRGB:
  either no ICC profile is loaded, or the sdr-adjust/treat-srgb policy is
  deliberately rendering as-is. Check `icc-profile` property and
  `sdr-adjust-gamma`. Note the stats Transfer is the *target* one; with a
  profile loaded it always reads the profile's TRC, and whether a gamma
  conversion actually happens is visible only in the source-side log line
  below.
- `-v` prints "Rendering SDR as-is on the profiled display: decoding <src> as
  <dst>" once per mapping change when the reinterpretation is active. Its
  absence with a profile loaded means either `--sdr-adjust-gamma=yes`/an
  explicit `--target-trc`, an undetectable profile TRC (libplacebo logs
  "Approximation gamma" instead of "Transfer function"), or a source that is
  not bt.1886/gamma2.2/srgb.
- Benchmark pipeline signatures include "ICC 3DLUT, color encoding" in the
  present pass when a profile is loaded - expected, not an error.

## Source anchors

- `video/out/d3d12/context.c`: `auto_output_color_bits`, `set_output_precision`,
  `color_depth`, `update_windows_output`/`target_csp`/`target_ref_luma`
- `subprojects/libplacebo/src/d3d12/swapchain.c`: `pick_format`,
  `output_color_space`, `apply_color_config`
- `video/out/gpu/d3d11_helpers.c`: `mp_dxgi_output_desc_from_hwnd`,
  `mp_dxgi_desc_to_color_space`
- `video/out/vo_gpu_next.c`: target-csp/hint flow, `sdr_render_as_is()`,
  `icc_sdr_transfer()`, treat-srgb-as-power22 blocks, `apply_target_options`,
  `update_icc`
- `subprojects/libplacebo/src/renderer.c`: `pass_fix_frames` (ICC target
  transfer override), `pass_output_target` (`pl_icc_encode`)
- `subprojects/libplacebo/src/shaders/icc.c`: TRC detection loop
  (`icc->csp.transfer`), `pl_icc_encode`
- `video/out/w32_common.c`: `get_color_profile` (GetICMProfileW)
- `TOOLS/d3d12-acceptance.py`: `output-format-auto-desktop-depth` case,
  `check_auto_swapchain_format`, `SHIPPED_DEFAULT_EXPECTED`,
  `write_icc_gamma`/`icc_sdr_gamma_cases` (synthetic ICC fixture)

## Last verified

2026-08-05: SDR gamma policy under an ICC target (see "Transfer / gamma").
Hardware functional acceptance with the 8K60 HDR AV1 fixture, `meson test`
264/264. Display unchanged from below.

2026-08-04: 10-bit SDR desktop (DELL G3223Q, NVIDIA panel 10 bpc), msovideo
sRGB profile active, ACM off. WARP and hardware functional acceptance 33/33;
manual 30 s benchmark (8K60 HDR, shipped defaults incl. ICC): 0/0/0,
p95 ratio 0.787.
