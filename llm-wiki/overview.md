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

Acceptance rule (manual benchmarks, user-run; the agent gate is the functional matrix via
`--no-benchmarks`): after warmup, 0 output drops / 0 vo-delayed / 0 mistimed at sync-interval 1
with audio and the stats overlay; GPU P95 < 80 % of the frame budget.

## Shipped defaults

`etc/mpv-d3d12.conf` is the canonical shipped-defaults file: `build-release.py` copies it to
`mpv.conf` next to `mpv.exe`/`mpv.com` (dev build dir and release zip), where Windows mpv loads
it automatically via the `exe_dir` config path. mpv loads ALL config files found across the
config layers and merges them (`player/configfiles.c` `load_all_cfgfiles`;
`options/path.c` priority `home` > `old_home` > `osxbundle` > `exe_dir` > `global`), so the
exe_dir defaults apply even when the user has their own `%APPDATA%\mpv\mpv.conf` - the user
config only overrides the options it sets. It sets `vo=gpu-next`,
`gpu-api=d3d12`, `hwdec=d3d12va`, `hwdec-codecs=all`, deband, 10-bit dither,
`icc-profile-auto` (display ICC profile, e.g. the msovideo_srgb sRGB clamp),
sigmoid/EWA-Lanczos scaling with anti-ringing 0.6, `display-resample` + interpolation with
`tscale=sphinx`, and the HDR peak/contrast settings. `%APPDATA%\mpv\mpv.conf` and
command-line options override it;
`--no-config` disables it; the code-level auto-probe order is unchanged.

The dev build's copy (`build/mpv.conf`) is refreshed manually after editing
`etc/mpv-d3d12.conf` (`Copy-Item etc/mpv-d3d12.conf build/mpv.conf`); a stale copy silently
changes the defaults (e.g. `icc-profile-auto` dropping out). The acceptance harness validates
the copy next to the binary against the same manifest (`exe_dir_default_errors`), so staleness
fails the gate. Note: a Meson build.ninja regeneration currently hangs on this machine (CMake
probes in `meson setup --reconfigure`); avoid `meson.build` edits until that is fixed (see
`log/recent.md`).

`TOOLS/d3d12-acceptance.py` injects the file into every case/benchmark (parsed to CLI options
after `--no-config`) and validates it against an expected manifest; the baseline/startup
benchmark profiles verify the recorded renderer options equal the file. The acceptance matrix
always tests the shipped defaults.

## Test windows: working desktop, forced foreground/focus

- mpv/test windows open on the working desktop with normal Windows activation
  (`ShowWindow(SW_SHOW)`/`SW_RESTORE` in w32_common.c): forced foreground + input focus.
  `--focus-on` is X11-only; on Windows activation on show is the default.
- The virtual-desktop machinery was removed 2026-08-04 (user decision, it proved unreliable
  and could perturb measured results): `TOOLS/virtual-desktop-lib.ps1`,
  `TOOLS/spawn-on-virtual-desktop.ps1`, `TOOLS/d3d12-acceptance-virtual-desktop.ps1`
  (SetVirtualDesktopId relocation + SW_SHOWMINNOACTIVE/SW_SHOWNOACTIVATE restore). Acceptance
  runs go through `TOOLS/d3d12-acceptance.py` directly, no wrapper.
- The acceptance script appends `D3D12_ACCEPTANCE_EXTRA_MPV_ARGS` (env, default empty) to
  every mpv command (generic debugging hook). The lifecycle Lua drives its own real
  minimize/restore transition from a normal activated start.
- Constraint: test windows use the physical display. A fullscreen G-Sync/FreeSync game puts
  the monitor into variable-refresh mode, so vsync-sensitive cases
  (`display-fps-override-mismatch`, benchmarks) fail until the game exits - display-state
  constraint, not a regression. mpv now activates over fullscreen apps, so never run the
  gates while a game is active anyway.

## Key files

- `video/out/d3d12/context.c`, `video/out/d3d12/hwdec_d3d12va.c`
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

## Published milestones

- mpv `8570b64500` (verified in history): zoomed EWA coverage and stable
  overlay startup.
- libplacebo `a838094d67` (per the 2026-08-02 log; not verifiable in the
  shallow subproject checkout - unverified): large polar downscales split
  into multiple dispatches.
