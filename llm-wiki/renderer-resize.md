# Renderer resize path and shader-recompile avoidance

## Summary

Window resizes used to stall playback for hundreds of milliseconds on the
native D3D12 path: every distinct scale ratio recompiled the EWA polar
sampling pass (observed on WARP: ~583 ms SPIR-V + ~876 ms DXBC per ratio).
Two fixes made the first resize near-instant and removed
per-ratio recompiles entirely:

1. libplacebo emits a size-independent polar variant on backends without
   specialization constants (D3D12, Vulkan portability, GL without spec
   consts).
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

## Fix 1: dynamic polar variant (`src/shaders/sampling.c`)

When `gpu && !gpu->limits.array_size_constants`, `pl_shader_sample_polar`
now emits `polar_sample_dynamic()`: the tap loops use a runtime `polar_bound`
UBO and `radius`/`ar_radius`/`scale` are runtime UBO values
(`sh_var*`, not `sh_const*`). The filter LUT stays a texture and is
re-uploaded when the ratio changes; the compiled pass text is identical for
all ratios.

The specialized (Vulkan non-portability) path is unchanged.

**Upscaling uses the unrolled sampler again (2026-12-23), without depending on the
ratio.** The filter radius is constant when upscaling, so the samples and their
constants are too. Only the number of texels a work group loads into shared memory
varies, and it is largest at a ratio of 1. `sizew`/`sizeh` are therefore sized for
that, and the used part (`iw`/`ih`) is a variable. One compiled shader serves all
upscaling sizes, with the same output as a specialized one. Downscaling widens the
filter with the ratio and keeps the loops with runtime bounds.
`pl_polar_recompile_test()` in libplacebo's `gpu_tests.c` compares the shader text
across output sizes in both directions.

GPU time per pass on an RTX 5070, `ewa_lanczos`, anti-ringing 0.6 to 0.8. In
parentheses the time to the first result, which a specialized shader needs again
for every new size:

| API | Scale | Specialized | Before 2026-12-23 | Now |
| --- | --- | --- | --- | --- |
| D3D12 | 1080p to 2160p | 1.05 ms (1060 ms) | 1.54 ms | 1.08 ms |
| D3D12 | 1080p to 1440p | 0.52 ms (1053 ms) | 0.85 ms | 0.57 ms |
| D3D11 | 1080p to 2160p | 1.02 ms (1032 ms) | 1.54 ms | 1.01 ms |
| OpenGL | 1080p to 2160p | 0.92 ms (204 ms) | 1.54 ms | 0.93 ms |
| D3D12 | 2160p to 1440p | 1.07 ms (1917 ms) | 1.54 ms | 1.35 ms |
| D3D12 | 2160p to 720p | 1.92 ms (5410 ms) | 2.57 ms | 2.6 to 2.8 ms |

- The first upscaling pass ever takes 0.8 to 1 s to compile with D3D11 and D3D12
  instead of 0.15 s. After that it comes from the shader cache (Fix 2).
- The runtime loops sample the texture directly, so large work groups only cost
  texture cache hits: they use 16x8 groups, a fragment shader without anti-ringing,
  and 32x32 groups only above a filter radius of 8 (downscaling by more than 2.5).
- Tried and rejected for downscaling: sharing texels between threads (slower with
  anti-ringing, 1.35 to 1.6-1.9 ms at 2160p to 1440p), and a lower fxc optimization
  level (compiles no faster; fxc is 60 to 80 % of the time). Compiling specialized
  shaders in the background would gain up to 0.3 ms per frame when downscaling, at
  the price of 2 to 5 s of CPU time for every window size.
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
- The dynamic polar variant costs a runtime radius check per tap; if GPU
  load ever becomes the bottleneck, revisit with a constant max-bound
  unrolled variant.
- **Open follow-up (needs a manual benchmark, not an agent gate):** the
  dynamic variant is gated on `!gpu->limits.array_size_constants`, so it also
  replaces the specialized path on **D3D11**, and it gives up *both*
  `textureGather` and the shared-memory tile in exchange for compile
  stability. A narrower fix was available and was not measured against it:
  keep the specialized path and only make `scale` a `sh_var` (the
  `sizew`/`sizeh` consts are already `PL_ALIGN2(..., 8)`-quantized by
  upstream's `dynamic_size`, so they change in steps, not per ratio). That
  would have removed most recompiles while keeping gather + shmem. Worth an
  A/B in a manual benchmark profile (EWA upscale and downscale, 8K source)
  before treating the current tradeoff as settled.
