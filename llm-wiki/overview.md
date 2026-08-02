# Overview

## What this project is

A private mpv fork that adds a native D3D12 video output path and D3D12VA hardware decoding:

- mpv sources live in this repository (`main` is the integration branch).
- `video/out/d3d12/context.c` implements the D3D12 RA/swapchain context for `vo=gpu` /
  `gpu-next` (`--gpu-api=d3d12 --gpu-context=d3d12`).
- `video/out/d3d12/hwdec_d3d12va.c` implements native zero-copy D3D12VA decoding on the same
  D3D12 device (NV12/P010/P012 wrapped as external textures).
- libplacebo is the renderer backend; the private `libplacebo-d3d12` branch is pinned into
  `subprojects/libplacebo` and contains the D3D12 device/queue/swapchain plumbing.

Remote: `https://github.com/Oblivionevil/mpvd3d12va`.

## Branches

| Branch | Purpose |
| --- | --- |
| `main` | Integration/release branch; `.github/workflows/release-on-merge.yml` builds and publishes Windows releases |
| `private/main` | mpv development branch (currently identical to `main`) |
| `libplacebo-d3d12` | Release branch of the D3D12 libplacebo, pinned into `subprojects/libplacebo` |
| `private/libplacebo-d3d12` | libplacebo development branch (may be ahead of `libplacebo-d3d12`) |

## Target invocation

```text
mpv --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 \
    --d3d12-sync-interval=1 --hwdec=d3d12va <video>
```

Acceptance rule: after warmup, 0 output drops / 0 vo-delayed / 0 mistimed at sync-interval 1 with
audio and the stats overlay; GPU P95 < 80 % of the frame budget.

## Key files

- `video/out/d3d12/context.c`, `video/out/d3d12/hwdec_d3d12va.c`
- `TOOLS/d3d12-acceptance.py`, `TOOLS/d3d12-acceptance-virtual-desktop.ps1`
- `TOOLS/lua/d3d12-benchmark.lua`, `TOOLS/lua/d3d12-stats-overlay.lua`
- `ci/build-win32.ps1`, `build-release.py`, `DOCS/release-build.md`

## Scope (version 1)

Single DIRECT queue for graphics/compute/transfers. Async compute/copy queues, cross-adapter,
protected content, Agility SDK, and DXC are deliberately not part of this series.
