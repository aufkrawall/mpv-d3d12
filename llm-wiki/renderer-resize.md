# Renderer resize path and shader-recompile avoidance

## Summary

Window resizes used to stall playback for hundreds of milliseconds on the
native D3D12 path: every distinct scale ratio recompiled the EWA polar
sampling pass (observed on WARP: ~583 ms SPIR-V + ~876 ms DXBC per ratio).
Two fixes made the first resize near-instant and removed
per-ratio recompiles entirely:

1. libplacebo emits a size-independent polar shader on backends without
   specialization constants (D3D11, D3D12, OpenGL, Vulkan portability).
2. libplacebo caches compiled DXBC bytecode in the `pl_cache`.

A third one, holding back `WM_SIZE` until the end of a drag, was removed again
(see below).

Commits: libplacebo `daf5e42` (`libplacebo-d3d12`; mirrored `772fdae0` in
the dedicated repo), mpv `4d3d03df8d` (win32 coalescing) + `5c93322fa0`
(acceptance coverage and harness hardening).

## Why the polar pass recompiled on resize

The D3D12 libplacebo backend advertises `max_constants = 0` and
`array_size_constants = false` (SM5.1/DXBC has no spec-constant or
push-constant path). `sh_const*` then falls back to baking the literal into
the GLSL header:

```c
GLSLH("const float "$" = float(%f); \n", id, *(float *) sc.data);
```

The polar sampler baked `scale`, `radius`, `ar_radius`, and the loop bounds
this way, so the whole pass GLSL changed whenever the scale ratio changed,
forcing a dispatch-cache miss and a full SPIR-V/HLSL/DXBC translation chain.

## Fix 1: one polar shader for all sizes (`src/shaders/sampling.c`)

Without specialization constants (`!gpu->limits.array_size_constants`: D3D11, D3D12,
OpenGL), `pl_shader_sample_polar()` emits `polar_sample_loops()`. The shader text does
not depend on the scale ratio or non-zero anti-ringing strength: `radius`,
`ar_radius`, `antiring`, `scale` and the loop bounds are uniforms. Narrow main
lobes / radii (`< sqrt(0.5)`, e.g. lowered `--scale-blur`) guard against zero
weight sums so pixel centers never produce `NaN`. The Vulkan path with
specialization constants is unchanged.

Since 2026-12-23 (libplacebo `363bd1e667`, `69acb62b2c`), replacing an unrolled variant
for upscaling that existed for a day:

- **Weights are a polynomial, not a texture** (`pl_filter_fit_poly()`, degree 11 in
  the squared distance, coefficients as uniforms). This saves one texture fetch per
  sample. The error is 4e-7 for `ewa_lanczos` and 8e-6 for `ewa_lanczos4sharpest`;
  the lookup table has 5e-5 to 9e-5. Filters that do not fit well enough (Robidoux,
  1e-3) keep the table.
- **The loops visit only samples inside the circle** (bounds computed for each row).
- **Anti-ringing has its own loops** over the few texels it needs.
- Fragment shader up to a radius of 7, 16x8 compute groups above.

GPU time per pass on an RTX 5070, D3D12, `ewa_lanczos`, anti-ringing 0.6 (ms).
"Release" is 0.42.0-d3d12-0.3, "per size" a shader compiled for one ratio, which takes
1 to 5 s of compile time for every new size:

| Scale | Release | Per size | Now, SDR | Now, HDR |
| --- | --- | --- | --- | --- |
| 1080p to 2160p | 1.54 | 1.05 | 1.00 | 1.00 |
| 2160p to 1440p | 1.54 | 1.07 | 1.09 | 1.08 |
| 2160p to 1080p | - | - | 0.91 | - |
| 2160p to 720p | 2.57 | 1.92 | 1.26 | 1.25 |
| 4320p to 1440p | - | - | 4.55 | 4.59 |
| 4320p to 2160p | - | - | 3.6 | - |

- D3D11: 2160p to 720p 0.90, 2160p to 1440p 1.15, 4320p to 1440p 3.6. OpenGL: 1080p to
  2160p about 1.05 (measured with some other load on the GPU).
- The first use compiles for about 0.1 s.
- The whole shipped configuration at 4320p to 1440p takes 9.9 ms: 5.1 for chroma
  upscaling and 4.7 for downscaling. Almost all of that is texture fetches, so going
  lower would need fewer samples, which means a different filter.
- Tried and rejected: `textureGather`, anti-ringing inside the main loop, leaving the
  innermost texels to the anti-ringing loop, 8x8 and 32x32 groups, sharing texels
  between threads, a lower fxc optimization level (compiles no faster).
- Tests in libplacebo's `gpu_tests.c`: `pl_polar_recompile_test()` compares the shader
  text across output sizes, `pl_polar_accuracy_test()` compares the pixels with a
  double precision CPU version (SDR and HDR, both kinds of weights, raster and
  compute). Its picture needs hard edges: noise never triggers anti-ringing.
- AMD and Intel GPUs were not measured.

### Libplacebo `$` formatting gotchas

- In `GLSL("...")` strings, `$` only resolves when written as a separate
  string-literal token `"$"` (the macro expands to `"_%hx"`); a literal `$`
  inside a string stays untouched and produces invalid GLSL.
- Inside `#pragma GLSL` blocks, `$name` refers to a C variable/parameter of
  the enclosing function and is substituted by `tools/glsl_preproc`.

## Fix 2: DXBC pl_cache (`src/d3d12/gpu_pass.c`)

`compile_shader()` now checks `pl_gpu_cache` before translating and stores
the DXBC blob (plus `num_workgroups_used`) under a signature covering GLSL
text, stage, SPIR-V toolchain signature, SPIRV-Cross version, D3DCompiler
version, and feature level. Cached entries are reinserted after PSO creation
so they survive dispatch-cache eviction. mpv attaches the cache via
`pl_gpu_set_cache(p->gpu, p->shader_cache.cache)` in `vo_gpu_next.c`, so
the cache is live on the D3D12 path and survives process restarts (disk
backing under the user cache dir).

## Live resize during a drag (`video/out/w32_common.c`)

Every `WM_SIZE` signals `VO_EVENT_RESIZE`, like in upstream mpv, so the picture
follows the window edge. Events are flags that the VO thread handles once per
iteration, so there is at most one `ResizeBuffers` per rendered frame no matter
how many messages arrive.

From 2026-08-03 to 2026-12-23 the event was held back until the mouse button was
released (`76dfce1e19`), because each size used to recompile the scaler. Fixes 1
and 2 removed that cost, and the assumption that DWM stretches the last buffer in
the meantime does not hold for `DXGI_SCALING_NONE`: the picture kept its old size
and the rest of the window stayed empty, on all backends. If a drag stutters, look
at `swapchain-resize` in `--perfprofiling` and for `Compiled new pass` first.

## Prepared frames and black bars (2026-12-27)

`pl_render_image_prepare()` gets a target without planes from mpv, and makes a scratch
texture for it. The renderer clips the crop of the target to that texture. It had the size
of the crop, but the crop keeps its offset in the window, so with a bar of N rows above the
picture the prepared frames lost their last N rows (likewise for columns). Since
2026-08-04. The scratch texture reaches to the end of the crop now.

- Shown with `interpolation-preserve=yes` (default) while interpolating, as the mixer uses
  cached frames of any size then. Snapping a window causes that: the window picker of
  Windows takes the focus, which switches VRR off and interpolation on.
- Without interpolation the size check rejected them, and each frame allocated its
  textures again. Measured on the RTX 5070 (4K 120 fps clip, window snapped twice): 3428 MB
  at most before, 1660 MB after; longest gap between presents 507 ms before (shaders for
  the wrong size), 20 ms after.
- In a log: the size of `(Re)creating WxH texture ...: renderer frame cache` has to match
  `Video display`, and it must not repeat for each frame.
- Test: `pl_render_prepare_offset_tests()` in libplacebo's `src/tests/gpu_tests.c`. It was
  run on WARP and the RTX without a separate libplacebo build: a file that includes
  `gpu_tests.c` and creates a `pl_d3d12`, compiled with the arguments of `renderer.c` and
  linked with the libraries of `mpv.exe` from `build/build.ninja`.

## Fullscreen resize aspect invariant (D3D12 HWND)

The Win32 thread changes the HWND client area before the VO thread handles the
resulting `VO_EVENT_RESIZE`. With `DXGI_SCALING_STRETCH`, DWM can stretch the
old window-sized backbuffer over the new fullscreen client area during that
gap. This is especially visible for a 2.40:1 source on a 16:9 display: the old
aspect-matched buffer is temporarily deformed instead of retaining its shape.

The D3D12 path now treats the swapchain size as a verified postcondition:

- HWND swapchains use `DXGI_SCALING_NONE`; DirectComposition/CoreWindow paths
  retain `DXGI_SCALING_STRETCH`. The old buffer therefore stays pixel-shaped
  until the correctly sized fullscreen buffer is ready.
- libplacebo reads `IDXGISwapChain3::GetDesc1` after `ResizeBuffers` and only
  reports success when width, height, and format exactly match the request.
- mpv independently checks the returned dimensions and the DXGI descriptor.
  A failed or mismatched resize is marked pending; `start_frame` does not hand
  the stale target to the renderer and retries at the next frame boundary.
  VRR timing is reset only after a verified resize succeeds.
- `--perfprofiling` records `swapchain-resize` events with requested/actual
  dimensions, elapsed time, failures, and retry recovery.

The geometry invariant is pinned by `test/aspect.c`: 3840x1600 into 3840x2160
must produce a 3840x1600 destination with 280 black rows above and below,
while an aspect-matched 1920x800 window has no borders. The libplacebo D3D12
test also verifies 64x64 -> 80x48 `ResizeBuffers` results and
`DXGI_SCALING_NONE` on the HWND swapchain.

## Split polar downscale (`dispatch_sampler` in `src/renderer.c`)

For pixel-quality invariants and the 2026-11-13 HDR/signed-RGB anti-ringing
correction, see [scaling quality](scaling-quality.md). Shader compilation/cache
success alone does not establish correct output pixels.

- Very large downscales widen the EWA kernel past the fragment
  implementation's 64-bit gather bookkeeping mask, so `dispatch_sampler`
  splits them into several bounded passes (`POLAR_MAX_STAGE_RADIUS = 15`).
  Triggers around >5x downscale with Jinc (8K -> 720p and beyond).
- The intermediate stages use their own `pl_shader_obj`
  (`struct sampler.stage_state`), not the final stage's. They run at a
  different scale ratio, so `cfg.blur` differs; sharing one object made
  `pl_filter_config_eq` fail on both calls and regenerated the polar filter
  (and re-uploaded its LUT) twice per frame, every frame. Output was still
  correct - upload and dispatch stay ordered on one command list - but the
  CPU cost was real.

## Interactive resize: refresh-rate query cost

- `update_display_info()` re-queries the refresh rate on every call (a mode
  or HDR switch can change it without a `WM_DISPLAYCHANGE`), but
  `mp_w32_displayconfig_get_refresh_rate()` runs `QueryDisplayConfig`, which
  enumerates every display path on the system, and the function is reached
  from ordinary window messages such as `WM_MOVE`. The query is rate-limited
  to 250 ms; a monitor change always forces it. A failed `GetMonitorInfoW`
  now returns early instead of falling through to `get_color_profile()` with
  an uninitialized `mi.szDevice`.

## Known non-issues

- The first resize can legitimately rebuild the whole pipeline once: the
  first frame renders before the swapchain output format/colorspace settles
  (tone-map/intermediate-format differences), and the first `VO_EVENT_RESIZE`
  reconfigures it. Subsequent scale changes must not recompile anything.
- OSC/OSD re-layout on resize compiles small OSD passes (single-digit to
  ~65 ms on WARP). This is unrelated to the scaler and not treated as a
  regression.

## Test harness gotchas (durable)

- `mpv.com` is a console wrapper that spawns `mpv.exe` as a child. Killing
  only `mpv.com` leaves `mpv.exe` holding the capture pipes and
  `proc.communicate()` hangs forever; kill the whole tree
  (`taskkill /PID <pid> /T /F`) on timeout (`run_process` in
  `TOOLS/d3d12-acceptance.py`).
- Console redirection through `mpv.com` does not capture `mpv.exe` output;
  always use `--log-file=...` for diagnostics.
- The `video-pts` property was removed in current mpv; poll
  `playback-time` (or `time-pos`) instead.
- EOF/loop restarts rebuild passes; the resize regression case uses a long
  generated clip (`deterministic-420-long.y4m`, 480 frames) so no restart
  lands inside the no-compile window.
- The resize Lua script self-terminates after 45 s so a broken case cannot
  stall the suite.

## Regression coverage

`TOOLS/d3d12-acceptance.py` runs `ewa-resize-no-recompile`
(`TOOLS/lua/d3d12-ewa-resize.lua`): resize 0.65x/0.85x/1.15x while playing
and once while paused, then asserts no `Compiled new pass (cache miss)` or
`Spent ... translating ...` between `playing step 1 ok` and `paused ok`.
WARP acceptance: 31/31 cases green, ~1 min.

## Diagnostics

- `--msg-level=vo/gpu-next/d3d12/libplacebo=debug` logs
  `Compiled new pass (cache miss)`, `Spent ... translating GLSL to SPIR-V /
  SPIR-V to HLSL / HLSL to DXBC`, and `Using cached DXBC shaders`.
- Swapchain resize timing: `Spent ... waiting for D3D12 queue idle before
  swapchain resize` and `Spent ... resizing D3D12 swapchain buffers`.
- mpv additionally logs `D3D12 swapchain resize: old -> new` and emits the
  `swapchain-resize` perf event. A failure is rate-limited and explicitly says
  that the resize will be retried before the next frame.

## Open questions / stale risk

- Unverified: whether the DXBC cache helps on real hardware as much as on
  WARP (WARP's D3DCompiler is slow; hardware PSO creation may dominate).
