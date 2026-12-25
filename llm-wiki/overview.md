# Overview

## What this project is

An mpv fork that adds a native D3D12 video output path and D3D12VA hardware decoding:

- mpv sources live in this repository (`d3d12` is the integration branch).
- `video/out/d3d12/context.c` implements the D3D12 RA/swapchain context for `vo=gpu` /
  `gpu-next` (`--gpu-api=d3d12 --gpu-context=d3d12`).
- `video/out/d3d12/hwdec_d3d12va.c` implements native zero-copy D3D12VA decoding on the same
  D3D12 device (NV12/P010/P012 wrapped as external textures).
- `video/out/d3d12/hwdec_d3d11va.c` implements zero-copy d3d11va decoding on the D3D12
  renderer via a same-adapter native D3D11 device + shared NT-handle textures + two shared
  fences (see [d3d11va-interop.md](d3d11va-interop.md)); requires the FFmpeg external-sync
  patch applied by `prepare_ffmpeg_d3d11va_sync()` in `build-release.py`.
- libplacebo is the renderer backend; the D3D12 libplacebo work branch
  (`https://github.com/aufkrawall/libplacebo`, branch `d3d12`) is pinned into
  `subprojects/libplacebo` and contains the D3D12
  device/queue/swapchain plumbing.

Remote: `https://github.com/aufkrawall/mpv-d3d12`.

## Branches

| Branch | Purpose |
| --- | --- |
| `d3d12` | mpv work/integration branch; releases are tagged here and built locally with `python build-release.py --release` (`.github/workflows/release-on-merge.yml` is the hand-dispatched fallback) |
| `master` | vanilla `mpv-player/mpv` upstream (tracked via the `upstream` remote); rebase base for `d3d12` |
| `https://github.com/aufkrawall/libplacebo:d3d12` | D3D12 libplacebo work branch, pinned into `subprojects/libplacebo` |

libplacebo follows the same model in its own repository: `d3d12` (work) +
`master` (vanilla `videolan/libplacebo`). Rebasing `d3d12` onto the updated
`master` keeps the D3D12 changes as a clean patch stack, which is the
prerequisite for future upstream PRs to mpv and libplacebo. The former
`private/*` dev branches were deleted from the remote on 2026-08-10; their
tips (`676443f6eb` mpv `private/main`, `a838094d67` libplacebo
`private/libplacebo-d3d12`) and the retired pre-rebase `d3d12` history are
contained in the local `backup/d3d12-pre-rebase` branches and archived in a
separate private repository; they are not part of the public `d3d12` history.

## Target invocation

```text
mpv --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 \
    --d3d12-sync-interval=1 --hwdec=d3d12va <video>
```

Acceptance rule (user-run benchmarks and explicitly requested acceptance runs):
after warmup, 0 output drops / 0 vo-delayed / 0 mistimed at sync-interval 1
with audio and the stats overlay; GPU P95 < 80 % of the frame budget.
Agents do not launch mpv playback or acceptance automatically after a build;
focused headless tests require a specific reason from the change or a user request.

## Shipped defaults

The compiled-in option defaults match vanilla mpv master, so with no config file the
binary behaves like vanilla mpv. The customized D3D12 configuration lives in
`etc/mpv-d3d12.conf`, the single source of truth: release archives ship it as `mpv\mpv.conf`
(an `mpv` subfolder next to mpv.exe), which vanilla mpv on Windows loads as the lowest-priority
global config layer (below the user config; mpv loads all config layers and merges them,
`player/configfiles.c` `load_all_cfgfiles`), so `%APPDATA%\mpv\mpv.conf` and command-line options still override
the options they set. The file is injected into every automatic acceptance case; the
harness verifies it against one manifest (`shipped_default_errors`) and the compiled-in
defaults against the vanilla sentinel manifest (`vanilla_default_errors`), so drift fails
the gate. The shipped configuration sets `vo=gpu-next`, `gpu-api=d3d12` +
`gpu-context=d3d12`, `hwdec=d3d12va`, `hwdec-codecs=all`, decoder queue (8 samples) +
startup prefill, deband, 10-bit dither, `icc-profile-auto` (display ICC profile, e.g. the
msovideo_srgb sRGB clamp; automatically unused while Windows color-manages the display
itself), `sdr-in-hdr-transfer=auto`, sigmoid/EWA-Lanczos scaling with anti-ringing 0.6,
`display-resample` + interpolation with `tscale=sphinx`, `swapchain-depth=6`, and the HDR
peak/contrast settings. Meson regeneration reconfigures the CMake subprojects
and can take several minutes; it completed on 2026-10-30. Git Perl needs its
MSYS named-object access during AOM configure: a restricted sandbox can leave
empty generated RTCD headers even when configure continues (see `log/recent.md`).
`build-release.py:patch_aom_rtcd_order` lists the RTCD headers as sources of every
`aom_rtcd` dependent, because Meson's CMake converter drops AOM's
`add_dependencies(<lib> aom_rtcd)`; without it parallel builds race the header
generation (`OSError: [Errno 22]`, see `DOCS/release-build.md`).

`TOOLS/d3d12-acceptance.py` injects the file into every case/benchmark (parsed to CLI options
after `--no-config`) and validates it against an expected manifest; the baseline/startup
benchmark profiles verify the recorded renderer options equal the file. The acceptance matrix
always tests the shipped defaults.

## Tests use a simulated display

- `--d3d12-test-display=<Hz>` (off by default) wraps a swapchain of our own
  (`video/out/d3d12/test_swapchain.c`) instead of a DXGI one. `display_sim.c` calculates the
  refreshes, with and without VRR, and has a unit test without real time
  (`test/display_sim.c`). `context.c` also replaces the refresh rate, the VRR range and the
  output description. Only the window, its size, focus and state are real.
- The refresh counter is a function of the CPU clock, so the measured rate is exact even if
  the machine misses most refreshes. With a real display this did not hold: 74 to 92 Hz were
  measured at 144 Hz under full load (2026-12-25).
- Not simulated: whether the driver really varies the refresh rate, scanout and the
  compositor. `--display-timing` measures those on request.

## Test windows: a desktop that is never shown

- `TOOLS/d3d12-acceptance.py` restarts itself on its own Win32 desktop
  (`CreateDesktop`, `TOOLS/hidden_desktop.py`); child processes inherit it. Verified
  2026-12-25: no mpv window on the working desktop and no focus change in 586 samples of the
  lifecycle case, while fullscreen, minimize, resize and VRR state changes work.
- DXGI reports such a window as occluded, and `Present(1)` alone does not block then. The
  frame latency waitable object still follows the display (143.96 Hz measured), and this is
  what libplacebo's D3D12 swapchain and `test/present_control.c` wait for.
- Whether a VRR display follows can only be seen with `--show-windows`.
- The harness appends `D3D12_ACCEPTANCE_EXTRA_MPV_ARGS` (env, default empty) to every mpv
  command (generic debugging hook).
- Virtual desktops of the task view were tried before and removed on 2026-08-04 (user
  decision, unreliable). Do not reintroduce them.

## Key files

- `video/out/d3d12/context.c`, `video/out/d3d12/hwdec_d3d12va.c`,
  `video/out/d3d12/hwdec_d3d11va.c` (zero-copy d3d11va interop)
- `TOOLS/d3d12-acceptance.py`
- `TOOLS/lua/d3d12-benchmark.lua`, `TOOLS/lua/d3d12-stats-overlay.lua`
- `ci/build-win32.ps1`, `build-release.py`, `DOCS/release-build.md`,
  `DOCS/d3d12.md` (acceptance harness usage), `etc/mpv-d3d12.conf` (shipped defaults)

## Scope (version 1)

Single DIRECT queue for graphics/compute/transfers. Async compute/copy queues, cross-adapter,
protected content, Agility SDK, and DXC are deliberately not part of this series.

## Documentation layout

- `DOCS/` keeps the vanilla upstream mpv docs plus durable user-facing
  project docs (`DOCS/d3d12.md`, `DOCS/release-build.md`). Upstream files
  must stay in place for rebases and the manpage build.
- `llm-wiki/` is the LLM-maintained derived memory. The former
  `DOCS/LLMWIKI.md` running log was merged here on 2026-08-03; see
  `d3d12-sync.md` for the timing model and `log/recent.md` for the
  migrated history.

## Renderer feature coverage

Validated with the 8K AV1/P010 hardware test clip on `gpu-next` with native
D3D12VA (last full matrix 2026-08-02, RTX 5090; WARP covers the same matrix
on the Basic Render Driver):

- EWA-Lanczos for scale/cscale/dscale with anti-ringing, zoom scale-up,
  sigmoid;
- interpolation: oversample, linear, Mitchell, Catmull-Rom, Gaussian,
  bicubic;
- tone-mapping variants, HDR10/scRGB output, Windows HDR auto-detect, peak
  detection;
- FP16/10-bit output (auto swapchain format follows the desktop bit depth,
  see `display-color.md`), deband/grain, dithering incl. error diffusion;
- lifecycle: resize, pause, seek, flush, format switch, minimize,
  fullscreen, monitor/HDR switch (runs never start minimized), plus a
  `vo=gpu` smoke test.

Automated coverage is documented in `DOCS/d3d12.md` and driven by
`TOOLS/d3d12-acceptance.py`.

Automatic D3D12 GPU deinterlacing is implemented behind `--deinterlace=auto`,
which the shipped `mpv.conf` enables (the compiled default stays `no`; manual
visual/performance acceptance on real interlaced clips is still pending).
The built-in `d3d12vpp` filter selects temporal native CUSTOM when eligible,
otherwise GPU BWDIF, preserves NV12/P010/P012, and outputs progressive frames at
field rate with progressive passthrough. The local zero-reference CUSTOM mode
repeats its first field and is excluded by the quality policy; GPU BWDIF passes
WARP and physical-GPU pixel readback. Temporal-native hardware and playback
acceptance remain pending. See `deinterlacing.md` for architecture and coverage.

## Published milestones

- mpv `9b8c679f61` (verified in history): zoomed EWA coverage and stable
  overlay startup.
- libplacebo `a838094d67` (per the 2026-08-02 log; not verifiable in the
  shallow subproject checkout - unverified): large polar downscales split
  into multiple dispatches.
