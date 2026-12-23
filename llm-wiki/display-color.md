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

## Native RGB range conversion and user hooks

`--video-range-conversion=no|full-to-limited|limited-to-full|limited-to-full-2x`
defaults to `no`. Shift+L cycles the four states in the shipped
`etc/input-d3d12.conf` (`mpv\input.conf` in the archive), matching the common
pctv/tvpc/tvpc-twice shader binding. The binary itself keeps mpv's binding of
that key (toggle infinite looping).

**`#` lines in `etc/input.conf` are not comments.** The file is compiled in and
`mp_input_load_config()` activates every line that does not start with `# `.
Until 2026-12 the cycle was bound there, so it replaced the vanilla binding in
every configuration, while this page claimed that it was only an example. Fork
bindings belong into `etc/input-d3d12.conf`; `test/test_shipped_input.py` pins
both files. User input.conf and script bindings retain normal precedence over
these layers (`input/input.c`); no user shader list is replaced or inspected to
implement that precedence.

The operation runs at MAINPRESUB / `PL_HOOK_RGB`, after source representation
decoding and before scaling, color management and subtitle composition.
Compression is `rgb * 219/255 + alpha * 16/255`; expansion is
`(rgb - alpha * 16/255) * 255/219`. Alpha is already premultiplied here, so
scaling the offset by alpha preserves transparent pixels. Alpha itself is
unchanged. Double expansion retains unclamped intermediate values. This is
an additional picture correction, independent of source range metadata and
`video-output-levels`. GPU and gpu-next share the same shader text. gpu-next
uses a color hook with a distinct signature per mode and can fuse the work;
it does not allocate an extra hook texture for the native operation.

The 2026-10-30 shader crash was in the split PRE path, not in the user's GLSL
or the decoder. `pass_read_image()` can leave either a shader or a texture
after an RGB hook. PRE previously called `pl_dispatch_finish()` on the null
shader after a texture-returning hook. It now calls `img_sh()` to sample that
texture before writing the persistent PRE composite. POST still never
reacquires the decoder surface. Debug logging reports
`Preparing RGB hook texture for cached PRE dispatch` once per renderer.

Source anchors: `video/out/gpu/range_conversion.c` / `.h`,
`video/out/gpu/video.c` (`pass_render_frame`, `gl_video_conf`),
`video/out/vo_gpu_next.c` (`update_options`), `etc/input-d3d12.conf`,
`subprojects/libplacebo/src/renderer.c` (`render_frame_cached`, `img_sh`).
Regression coverage: `test/gpu_range_conversion.c` (offscreen WARP shader
readback, alpha, repeated hooks, live signature changes and PRE/POST source
lifetime), libplacebo `src/tests/gpu_tests.c` (user shaders through PRE/POST),
and `range_conversion_cases()` / `TOOLS/lua/d3d12-range-conversion.lua`
(user-run playback, Shift+L precedence, depth 2).

Last source-verified: 2026-10-30 against the dump and implementation.
The focused `gpu-range-conversion` offscreen WARP test passed; the extended
libplacebo GPU test source compiled, but its full GPU suite was not run.
Hardware playback and acceptance remain user-run; the offscreen WARP check
does not establish hardware playback smoothness.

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

## HDR output (Windows in HDR mode)

- Detection and configuration are per frame: `update_windows_output()` reads
  `DXGI_OUTPUT_DESC1` (color space, luminances, primaries), mpv turns it into
  the colorspace hint, and `apply_color_config()` selects `R10G10B10A2_UNORM`
  + `RGB_FULL_G2084_NONE_P2020` (12) and sends HDR10 metadata. A runtime HDR
  toggle is picked up through `IDXGIFactory1::IsCurrent()`.
- **The display profile must never reach an HDR target.** Two independent
  ways it used to (both fixed 2026-08-05):
  1. `hint = p->icc_profile->csp` replaced the entire hint, including a PQ
     one, so the swapchain stayed SDR and native HDR output never happened at
     all. With `icc-profile-auto` shipped on and Windows practically always
     returning a profile, that was every HDR playback.
  2. `target->icc` stayed attached, so libplacebo's `pass_fix_frames`
     overrode the target transfer with the profile's and `pl_icc_encode`
     wrote SDR-encoded values into a PQ-tagged swapchain.
- Now: `update_output_state()` (`vo_gpu_next.c`) derives `hdr_output` from the
  target the swapchain handed out and drops the profile for it (`icc_active`),
  the hint block skips the ICC override when the hint or the current output is
  HDR, and an explicit `--icc-profile` logs one warning. A state change sets
  `flush_cache`, because queued frames were mapped for the previous output.
- SDR sources on a PQ target have no passthrough: `--sdr-in-hdr-transfer`
  (`auto` default, else `gamma2.2`/`srgb`/`keep`) decides the decode curve,
  applied in `sdr_source_transfer()` alongside the ICC case. Rationale:
  bt.1886 (~2.4) is darker than the same file on an SDR desktop, Windows'
  own assumption for other applications' SDR content is piecewise sRGB
  (brighter than 2.2), and 2.2 is the curve that keeps a file looking the
  same in both desktop modes.
- `auto` picks `srgb` when the display profile carries an **MHC2** tag with a
  non-identity transfer LUT (`icc_has_display_lut()`). Windows programs that
  tag into the display pipeline, so it corrects everything on screen and is
  calibrated against Windows' sRGB encode; matching that encode makes the
  correction land exactly once, like for every other application. Only the
  presence of a non-identity LUT is detected, never what its curve does.
  Verified against `C:\Netzwerk\srgb_to_gamma2p2_sdr.icm` ("sRGB to
  Gamma2.2", identity matrix, 1024-entry LUT = `sRGB_encode(x^2.2)`, peakCLL
  80) and against the machine's msovideo sRGB profile, which also carries one.
- Tone mapping still runs on an HDR target: libplacebo maps the source peak to
  the display peak from `DXGI_OUTPUT_DESC1`. It is only a no-op when the
  display peak reaches the content peak. True passthrough would be
  `--target-colorspace-hint-mode=source` plus `--tone-mapping=clip`.
- `pl_swapchain_colorspace_hint()` arrives once per presented frame.
  `apply_color_config()` therefore early-outs on unchanged
  format/color space/output csp (2026-08-05); before that it ran
  `CheckColorSpaceSupport` + `SetColorSpace1` + `QueryInterface` +
  `SetHDRMetaData` on every frame. The D3D11 backend always had this.

## ACM (Automatic Color Management)

- Detected per display via `DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2`
  (Windows 11 24H2, type 15) in `mp_w32_displayconfig_get_color_mode()`:
  `activeColorMode` is SDR / WCG (= ACM on) / HDR. The types are defined
  locally in `displayconfig.c`, because the toolchain's `wingdi.h` may predate
  them. An older Windows fails the request, which reads as UNKNOWN and keeps
  the historic behavior. Polled with the refresh rate (250 ms, same
  QueryDisplayConfig cadence), because toggling HDR or ACM changes neither the
  monitor handle nor sends a message. The earlier claim that only the
  undocumented `MonitorDataStore` registry keys expose this is obsolete.
- With ACM **off** (current machine), mpv's own ICC path is the correct
  mechanism.
- With ACM **on** (WCG), Windows transforms every application's output through
  the display profile itself, so `w32_common.c` stops exposing the profile
  (`display_is_color_managed()`, reported as VO_TRUE with no data so the
  caller drops a loaded profile without warning about a failure). The old
  "disable icc-profile-auto yourself" caveat in `etc/mpv-d3d12.conf` is gone.
- HDR mode deliberately does **not** suppress the profile at the w32 layer:
  Windows does not color-manage what an application presents there, and the
  profile still carries the MHC2 information the renderer wants to read. The
  consumer decides - `vo_gpu_next.c` drops it for an HDR target.

## Reference white (system SDR white level)

- `mp_dxgi_sdr_white_level_from_hwnd()` reports the Windows "SDR content
  brightness" level, which mpv uses as the reference white for SDR sources,
  the OSD and the SDR target (`get_ref_luma()`/`use_ref_luma()`).
- It is only reported while the display runs in an advanced color mode.
  `DISPLAYCONFIG_SDR_WHITE_LEVEL` returns the fixed nominal 1000 units
  (= 80 nits) on an SDR desktop, which describes nothing about the display -
  no setting changes it - so it is suppressed there (2026-08-05) and callers
  keep libplacebo's standard 203 nits.
- Luminance-neutral on an SDR target: the same value scales the tone curve's
  output peak *and* the encode (`pl_shader_delinearize()` normalizes by
  `csp_max`), so it cancels. Measured on a full PQ luminance ramp rendered
  through the real path: new default vs forced 80 differs by at most
  0.5/255, while two runs with identical settings differ by up to 1.0/255
  (deband/temporal dither noise) - i.e. below the noise floor.
- What it fixes is the reported target color space: the stats overlay's
  "Display:" line prints `video-target-params` min/max luma and shows it only
  when they differ from libplacebo's SDR defaults (203 / 0.203). A forced 80
  made that line permanently visible with a number that never affected
  playback. It now reads 203, and the line only remains for the black point,
  which is real renderer input (0 from an ICC profile claiming infinite
  contrast, 0.088 from this display's EDID `MinLuminance` without one).
- Known limitation: with an ICC profile attached, the target black point comes
  from the profile, so `--target-contrast` is ineffective (the analogous
  target-side override problem as the SDR gamma one). `pl_icc_params` has no
  contrast field, so fixing it needs a libplacebo change; not done.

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
  present pass when a profile is loaded - expected, not an error. On an HDR
  target they must NOT appear, and neither must the libplacebo lines "Spent
  ... generating ICC 3DLUT"/"pl_icc_encode": the profile is dropped there.
- `-v` one-liners for the HDR path: "display color mode: SDR|WCG|HDR" (w32,
  on change), "Output state: HDR|SDR target, display profile
  applied|dropped|none", "Display profile installs a hardware transfer LUT
  (MHC2)", "Rendering SDR as-is on the HDR desktop: decoding <src> as <dst>".
- No HDR10 output on an HDR display: check that the swapchain line reports
  color space 12. Color space 0 with "Windows HDR auto-detect: ... mode
  HDR10/PQ" means the hint never reached DXGI (the 2026-08-05 bug class);
  "DXGI color space 12 is unavailable" means the driver refused it.

## Source anchors

- `video/out/d3d12/context.c`: `auto_output_color_bits`, `set_output_precision`,
  `color_depth`, `update_windows_output`/`target_csp`/`target_ref_luma`
- `subprojects/libplacebo/src/d3d12/swapchain.c`: `pick_format`,
  `output_color_space`, `apply_color_config`
- `video/out/gpu/d3d11_helpers.c`: `mp_dxgi_output_desc_from_hwnd`,
  `mp_dxgi_desc_to_color_space`
- `video/out/vo_gpu_next.c`: target-csp/hint flow, `sdr_render_as_is()`,
  `sdr_source_transfer()`, `update_output_state()`, `icc_has_display_lut()`,
  treat-srgb-as-power22 blocks, `apply_target_options`, `update_icc`
- `video/out/gpu/video.c`/`video.h`: `--sdr-in-hdr-transfer`
  (`enum sdr_in_hdr_transfer`)
- `video/out/win32/displayconfig.c`: `mp_w32_displayconfig_get_color_mode`
- `subprojects/libplacebo/src/renderer.c`: `pass_fix_frames` (ICC target
  transfer override), `pass_output_target` (`pl_icc_encode`)
- `subprojects/libplacebo/src/shaders/icc.c`: TRC detection loop
  (`icc->csp.transfer`), `pl_icc_encode`
- `video/out/w32_common.c`: `get_color_profile` (GetICMProfileW),
  `display_is_color_managed`, color-mode polling in `update_display_info`
- `TOOLS/d3d12-acceptance.py`: `output-format-auto-desktop-depth` case,
  `check_auto_swapchain_format`, `SHIPPED_DEFAULT_EXPECTED`,
  `write_icc_gamma`/`icc_sdr_gamma_cases` (synthetic ICC fixture),
  `hdr_output_cases`/`check_hdr_output_policy`/`hdr_sdr_decode_check`

## Last verified

2026-08-05 (later): HDR output policy (see "HDR output" and "ACM"). Full
hardware functional acceptance 48/48 with the 8K60 HDR AV1 fixture,
`meson test -C build -t 2` 262/264 (the two failures are the pre-existing
libxml2 shell tests, exit 127, no POSIX shell). The HDR paths were exercised
by forcing them (`--d3d12-output-csp=pq`, `--target-trc=pq`) because the test
display has HDR disabled; behavior on a display actually running in HDR mode
is unverified end-to-end. `mp_w32_displayconfig_get_color_mode()` reports SDR
on this machine, i.e. the query works (a failing query would read "unknown").

2026-08-05: SDR gamma policy under an ICC target (see "Transfer / gamma").
Hardware functional acceptance with the 8K60 HDR AV1 fixture, `meson test`
264/264. Display unchanged from below.

2026-08-04: 10-bit SDR desktop (DELL G3223Q, NVIDIA panel 10 bpc), msovideo
sRGB profile active, ACM off. WARP and hardware functional acceptance 33/33;
manual 30 s benchmark (8K60 HDR, shipped defaults incl. ICC): 0/0/0,
p95 ratio 0.787.
