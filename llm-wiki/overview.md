# Overview

## What this project is

A private mpv fork that adds a native D3D12 video output path and D3D12VA hardware decoding:

- mpv sources live in this repository (`d3d12` is the integration branch).
- `video/out/d3d12/context.c` implements the D3D12 RA/swapchain context for `vo=gpu` /
  `gpu-next` (`--gpu-api=d3d12 --gpu-context=d3d12`).
- `video/out/d3d12/hwdec_d3d12va.c` implements native zero-copy D3D12VA decoding on the same
  D3D12 device (NV12/P010/P012 wrapped as external textures).
- libplacebo is the renderer backend; the D3D12 libplacebo work branch
  (`https://github.com/Oblivionevil/libplacebo`, branch `d3d12`) is pinned into
  `subprojects/libplacebo` and contains the D3D12
  device/queue/swapchain plumbing.

Remote: `https://github.com/Oblivionevil/mpvd3d12va`.

## Branches

| Branch | Purpose |
| --- | --- |
| `d3d12` | mpv work/integration branch; `.github/workflows/release-on-merge.yml` builds and publishes Windows releases |
| `master` | vanilla `mpv-player/mpv` upstream (tracked via the `upstream` remote); rebase base for `d3d12` |
| `https://github.com/Oblivionevil/libplacebo:d3d12` | D3D12 libplacebo work branch, pinned into `subprojects/libplacebo` |
| `private/*` | development branches (may be ahead of the release branches) |

libplacebo follows the same model in its own repository: `d3d12` (work) +
`master` (vanilla `videolan/libplacebo`). Rebasing `d3d12` onto the updated
`master` keeps the D3D12 changes as a clean patch stack, which is the
prerequisite for future upstream PRs to mpv and libplacebo.

## Target invocation

```text
mpv --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 \
    --d3d12-sync-interval=1 --hwdec=d3d12va <video>
```

Acceptance rule: after warmup, 0 output drops / 0 vo-delayed / 0 mistimed at sync-interval 1 with
audio and the stats overlay; GPU P95 < 80 % of the frame budget.

## Shipped defaults

`etc/mpv-d3d12.conf` is the canonical shipped-defaults file: `build-release.py` copies it to
`mpv.conf` next to `mpv.exe`/`mpv.com` (dev build dir and release zip), where Windows mpv loads
it automatically via the `exe_dir` config path (`options/path.c` `config_dirs` order:
`home` > `old_home` > `osxbundle` > `exe_dir` > `global`). It sets `vo=gpu-next`,
`gpu-api=d3d12`, `hwdec=d3d12va`, `hwdec-codecs=all`, deband, 10-bit dither, sigmoid/EWA-Lanczos
scaling with anti-ringing 0.6, `display-resample` + interpolation with `tscale=sphinx`, and the
HDR peak/contrast settings. `%APPDATA%\mpv\mpv.conf` and command-line options override it;
`--no-config` disables it; the code-level auto-probe order is unchanged.

`TOOLS/d3d12-acceptance.py` injects the file into every case/benchmark (parsed to CLI options
after `--no-config`) and validates it against an expected manifest; the baseline/startup
benchmark profiles verify the recorded renderer options equal the file. The acceptance matrix
always tests the shipped defaults.

## Test windows: virtual desktop, never focus-stealing

- All mpv/test windows run on a dedicated test virtual desktop, never on the working desktop
  (desktop 1), and never steal focus from a fullscreen application there (verified with
  Heroes of the Storm: foreground HWND unchanged through a full 32-case WARP run).
- Mechanism (no virtual-desktop switch!): mpv starts with `--window-minimized=yes` (first
  show = SW_SHOWMINNOACTIVE, no activation), the wrapper relocates the window to the test
  desktop via `SetVirtualDesktopId`, then restores it with SW_SHOWNOACTIVATE. mpv on Windows
  always activates on show otherwise (`ShowWindow(SW_SHOW)` in w32_common.c); `--focus-on`
  is X11-only.
- Scripts: `TOOLS/d3d12-acceptance-virtual-desktop.ps1` (acceptance),
  `TOOLS/spawn-on-virtual-desktop.ps1` (generic, `-NoFocus` for mpv-like programs),
  shared COM plumbing in `TOOLS/virtual-desktop-lib.ps1`.
- The acceptance script appends `D3D12_ACCEPTANCE_EXTRA_MPV_ARGS` (env) to every mpv command.
  The lifecycle Lua forces a real minimize/restore transition when started minimized.
- Constraint: the test virtual desktop does not change the physical display. A fullscreen
  G-Sync/FreeSync game on desktop 1 puts the monitor into variable-refresh mode, so
  vsync-sensitive cases (`display-fps-override-mismatch`, benchmarks) fail until the game
  exits - display-state constraint, not a regression (32/32 passes with idle display).

## Key files

- `video/out/d3d12/context.c`, `video/out/d3d12/hwdec_d3d12va.c`
- `TOOLS/d3d12-acceptance.py`, `TOOLS/d3d12-acceptance-virtual-desktop.ps1`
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
- FP16/10-bit output, deband/grain, dithering incl. error diffusion;
- lifecycle: resize, pause, seek, flush, format switch, minimize,
  fullscreen, monitor/HDR switch (runs never start minimized), plus a
  `vo=gpu` smoke test.

Automated coverage is documented in `DOCS/d3d12.md` and driven by
`TOOLS/d3d12-acceptance.py`.

## Published milestones

- mpv `8570b64500` (verified in history): zoomed EWA coverage and stable
  overlay startup.
- libplacebo `a838094d67` (per the 2026-08-02 log; not verifiable in the
  shallow subproject checkout - unverified): large polar downscales split
  into multiple dispatches.
