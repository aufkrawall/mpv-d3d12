# mpv D3D12 (mpv-d3d12)

A Windows-focused fork of [mpv](https://github.com/mpv-player/mpv) that adds a
native **Direct3D 12** video output path and **zero-copy D3D12VA** hardware
decoding, together with a matching libplacebo fork
([aufkrawall/libplacebo](https://github.com/aufkrawall/libplacebo)) that
provides the D3D12 renderer backend.

- Branch model: `master` tracks `mpv-player/mpv`; `d3d12` is the integration
  branch rebased onto it. The libplacebo fork follows the same model against
  `videolan/libplacebo`.
- Status: active development, Windows 10/11 x64. Release archives are built and
  published by CI on `v*` tag pushes (`.github/workflows/release-on-merge.yml`).

## Features over vanilla mpv

- **Native D3D12 video output** (`video/out/d3d12/`): full RA context and DXGI
  swapchain on D3D12 — `--vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12`.
  Windows HDR auto-detection (monitor DXGI color space, bit depth, HDR
  luminance metadata, system SDR-white level; HDR10/PQ or scRGB swapchain),
  with explicit `--d3d12-output-*` manual overrides.
- **Zero-copy D3D12VA hardware decoding**: NV12/P010/P012 frames are wrapped as
  external textures on the same D3D12 device as the renderer — no CPU download
  and no `CopyTextureRegion` in the native path (`d3d12va-copy` remains a
  separate fallback, never a replacement).
- **Managed VRR** (`--d3d12-vrr=no|yes|auto`): focus-gated tear-present with
  driver-LFC-style frame doubling (video rate × m on the display grid);
  `auto` verifies engagement with the vsync estimator and reverts on non-VRR
  displays; interpolation is suppressed while engaged;
  `--d3d12-vrr-pause-refresh` keeps a VRR panel at its maximum rate while
  paused. Tearing otherwise only via explicit `--d3d12-sync-interval=0`.
- **Frame generation** (`--frame-gen=rife`, default off): external fp32 RIFE
  4.25 `.fgm` models executed as libplacebo compute (shader / DirectML /
  ONNX-DirectML backends), flow divisions 1/2/4, display-grid pacing, EMA
  budget governor, per-vsync profiling (`video/out/fg/`, `pl_synth_*` API in
  the libplacebo fork`). Model weights are not bundled; download separately
  (source and license in `THIRD-PARTY-NOTICES.md`).
- **Automatic GPU deinterlacing** (`--deinterlace=auto`, default off pending
  manual visual/performance acceptance): D3D12 VIDEO_PROCESS temporal CUSTOM
  when eligible, otherwise GPU BWDIF, at field rate; decoded pixels stay on
  the D3D12 device.
- **HDR & color pipeline**: HDR peak detection with wall-clock rise/fall rate
  limits and spatial scene-cut detection, contrast recovery, display ICC
  profile auto-loading (`--icc-profile-auto`), `--sdr-in-hdr-transfer`,
  `--video-range-conversion` (Shift+L cycling), EWA anti-ringing correction
  for linear HDR / signed RGB.
- **Timing & performance**: `--d3d12-sync-interval`, display-resample +
  sphinx interpolation, swapchain-depth tuning, startup prefill,
  `--perfprofiling` per-frame timing logs, native 1024-thread compute-group
  limit usage for polar scalers.
- **FFmpeg 9.0.2** with D3D12VA fixes (MPEG-2 open-GOP corruption, AV1
  reference-only slot handling on AMD GPUs) and a feature-parity allowlist
  for codecs removed in FFmpeg 9.0.

## Configuration model

The **compiled-in option defaults match vanilla mpv master** — with no config
file anywhere, this binary behaves like vanilla mpv. The customized D3D12
configuration ships as **`mpv\mpv.conf`** (an `mpv` subfolder next to
`mpv.exe`) in release archives
(single source of truth: [`etc/mpv-d3d12.conf`](etc/mpv-d3d12.conf)). Vanilla
mpv on Windows loads that subfolder as its lowest-priority *global* config
layer, below the user config, so
`%APPDATA%\mpv\mpv.conf` and command-line options still override the options
they set; deleting the shipped `mpv\mpv.conf` restores vanilla behavior.

Target invocation (as set by the shipped configuration):

```text
mpv --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 \
    --d3d12-sync-interval=1 --hwdec=d3d12va <file>
```

## Building

Windows x64, static CRT (`-Db_vscrt=mt`): Visual Studio 18 with Windows SDK
10.0.26100.0, LLVM clang-cl/lld-link/llvm-rc, NASM, Rust nightly, Meson >= 1.11,
Ninja. All dependencies come from Meson wraps / pinned subprojects.

```powershell
python build-release.py                                          # full setup + build + zip into dist/
.\TOOLS\dev-shell.ps1 ninja -C build mpv.exe mpv.com             # incremental rebuild
```

See [DOCS/release-build.md](DOCS/release-build.md) for toolchain details and
the release tag scheme.

## Testing

[`TOOLS/d3d12-acceptance.py`](TOOLS/d3d12-acceptance.py) drives a WARP
(software) and hardware acceptance matrix plus timed benchmark profiles. It
injects `etc/mpv-d3d12.conf` into every case and guards both the shipped file
(`shipped_default_errors`) and the vanilla compiled-in defaults
(`vanilla_default_errors`). Acceptance rule: after warmup, 0 output drops /
vo-delayed / mistimed frames at sync-interval 1 with audio and the stats
overlay active; GPU P95 below 80 % of the frame budget. See
[DOCS/d3d12.md](DOCS/d3d12.md).

## Scope & limitations

- Version-1 scope: one D3D12 DIRECT queue for libplacebo graphics, compute and
  transfers (FFmpeg owns a separate VIDEO_DECODE queue on the same device;
  eligible native deinterlacing adds a VIDEO_PROCESS queue). Async
  compute/copy queues, cross-adapter, protected content, Agility SDK and DXC
  are deliberately out of scope.
- The D3D12 path is Windows-only; on other platforms this fork builds and
  behaves like vanilla mpv.
- Shader Model 5.1 FP32 arithmetic; FP16 (`rgb16hf`/`rgba16hf`) intermediate
  storage with dithering only at final quantization — precision is never
  reduced as a performance workaround.

## Upstream & contributing

This is a downstream fork: `master` tracks `mpv-player/mpv` and `d3d12` is
rebased onto it; the libplacebo fork follows the same model against
`videolan/libplacebo`. Upstream submissions belong to the upstream projects.

## License

mpv is **GPL-2.0-or-later** (`LICENSE.GPL`, `LICENSE.LGPL`). The release bundle
is effectively **GPL-3.0-or-later** (FFmpeg built `gpl=enabled,
version3=enabled`; x265 and rubberband are GPL-2.0-or-later); libplacebo is
**LGPL-2.1-or-later**; srt/subrandr are MPL-2.0. See
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for the full verified component
inventory. Corresponding source: this repository plus `build-release.py`
(pinned dependency revisions) and the libplacebo fork.
