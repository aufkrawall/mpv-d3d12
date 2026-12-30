# mpv D3D12 (mpv-d3d12)

A Windows-focused fork of [mpv](https://github.com/mpv-player/mpv) that adds a
native **Direct3D 12** video output path and **zero-copy D3D12VA** hardware
decoding, together with a matching libplacebo fork
([aufkrawall/libplacebo](https://github.com/aufkrawall/libplacebo)) that
provides the D3D12 renderer backend.

- Branch model: `master` tracks `mpv-player/mpv`; `d3d12` is the integration
  branch, rebased onto `master` in batches. It currently sits on mpv master as
  of 2026-11-03 (`3138fc8eea`), so it is not vanilla mpv from today - a rebase
  onto current upstream master is pending. The libplacebo fork follows the same
  model against `videolan/libplacebo`.
- Status: active development, Windows 10/11 x64. Release archives are built on
  the maintainer's machine with `python build-release.py --release` and
  published with `TOOLS/publish-release.sh`; the GitHub workflow
  (`.github/workflows/release-on-merge.yml`) is a hand-dispatched fallback that
  runs the same steps on a GitHub-hosted runner.

## Support

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor%20on%20GitHub-%23EA4AAA?style=for-the-badge&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/aufkrawall)
[![Ko-fi](https://img.shields.io/badge/Support%20on%20Ko--fi-%23FF6433?style=for-the-badge&logo=kofi&logoColor=white)](https://ko-fi.com/aufkrawall)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-%23FFDD00?style=for-the-badge&logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/aufkrawall)

Support through GitHub Sponsors, Ko-fi, or Buy Me a Coffee helps with development time, hardware, and tooling. My
other open-source projects would also profit from donations; more are listed on
[my GitHub profile](https://github.com/aufkrawall?tab=repositories).

## Download

Prebuilt Windows x64 archives live on the
[releases page](https://github.com/aufkrawall/mpv-d3d12/releases). Each release
carries `mpv-windows-x86_64.zip` and the `d3d12-acceptance.json` report produced
by the same release build. The zip is self-contained (static CRT, nothing to
install): unpack it anywhere and start `mpv.exe` or `mpv.com`. It contains:

- `mpv.exe`, `mpv.com` and the register scripts. The Vulkan loader is linked
  statically, so no Vulkan loader DLL is included.
- `mpv\mpv.conf` and `mpv\input.conf`: the shipped configuration described under
  [Configuration model](#configuration-model). Both sit in the lowest-priority
  global config layer, so a config in `%APPDATA%\mpv` overrides them, and
  deleting `mpv\mpv.conf` restores vanilla mpv behavior.
- `LICENSE.GPL`, `LICENSE.GPL3`, `LICENSE.LGPL` and `THIRD-PARTY-NOTICES.md`.

Requires Windows 10/11 x64 and a D3D12-capable GPU driver; `--d3d12-warp=yes`
runs without a suitable GPU. The builds are not Authenticode-signed, so
SmartScreen warns on first launch.

## Improvements over upstream

Both forks keep upstream `master` untouched and carry their changes on their
`d3d12` branch; the lists below are the fork's user-facing delta against vanilla
mpv and `videolan/libplacebo` master. Every fork option is documented in the man
page, including ones deliberately not listed here (`--frame-gen` and its
relatives ship but stay out of this feature list; see `DOCS/man/options.rst`).
Option reference:
[`DOCS/man/options.rst`](DOCS/man/options.rst); renderer model and acceptance
harness: [`DOCS/d3d12.md`](DOCS/d3d12.md).

### mpv fork

Vanilla mpv has no Direct3D 12 support at all: no `d3d12` GPU API, no D3D12
context, no D3D12VA decode path. The renderer, the hardware decoding path and
everything built on top of them are fork-only.

**Video output**

- **Native D3D12 backend** (`video/out/d3d12/`,
  `--vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12`): libplacebo `pl_d3d12`
  device plus a DXGI `FLIP_DISCARD` swapchain with a frame-latency waitable
  object. `--d3d12-adapter` (DXGI high-performance default, `help` lists
  adapters), `--d3d12-warp=auto|no|yes`,
  `--d3d12-feature-level=11_0..12_2`, and window or DirectComposition
  swapchains via `--d3d12-output-mode`. Resize, restore and fullscreen
  transitions keep the video's aspect ratio instead of stretching the frame
  for the duration of the handoff.
- **Windows HDR auto-detection**: the monitor's DXGI color space, desktop bit
  depth, HDR luminance metadata and system SDR-white level are queried before
  the first frame and again after monitor or Windows HDR-setting changes. SDR
  gets an SDR swapchain, HDR gets HDR10/PQ or scRGB as reported
  (`--d3d12-output-format`, `--d3d12-output-csp`), and explicit D3D12 output
  options stay manual overrides. Impossible metadata (an HDR peak below the
  system's own SDR-white level) clamps to SDR white with a warning instead of
  tone-mapping HDR below the desktop's configured SDR level. Reference white
  is only reported in an advanced-color mode, and an ICC target no longer
  defeats the SDR gamma policy or wins the SDR passthrough on ambiguous
  display curves.
- **Managed VRR** (`--d3d12-vrr=no|yes|auto`, `--d3d12-vrr-focus-only`,
  `--d3d12-vrr-min-rate`): focus-gated tear present at a declared
  `m × frame rate` grid on the panel's actual refresh grid, with `m` above the
  display's VRR floor (taken from EDID adaptive-sync or range-limits data,
  otherwise bounded by half the reported rate) and presenting each frame at
  least twice - 24 fps on a 48-144 Hz panel declares 72 Hz, 60 fps declares
  120 Hz. `auto` verifies engagement by measuring the refresh rate, which does
  not depend on how busy the machine is, and
  reverts to the configured synchronized interval if the panel stays at its
  nominal rate for three seconds: it keeps the previous declared scheduler clock on a monotonic
  timeline derived from actual `Present()` submissions while the panel
  settles, switches to the lowest usable whole-vblank grid at or above the
  attempted target, and tries that display/focus signature again only after
  10 seconds, then at growing intervals of up to 10 minutes. Interpolation is suppressed while engaged and resumes on
  disengage; every timeline switch retimes queued frame slots and rebases the
  A/V controller instead of dropping or holding a frame, and windows moved to
  a display with a different rate re-evaluate from a clean slate.
- **Pause refresh** (`--d3d12-vrr-pause-refresh=auto|yes|no`): keeps a VRR
  panel at its maximum refresh rate while paused by re-presenting the cached
  frame once per refresh, because a paused player otherwise stops presenting
  and driver-side windowed VRR drops the panel to its floor. `auto` needs
  focus and an EDID-declared range; no driver setting is touched, the reached
  cadence is logged, and it never runs at sync interval 0 or while minimized.
- **Pacing and vsync fixes for both DXGI backends** (`video/out/dxgi_vsync.c`,
  `video/out/dxgi_present_sync.c`, also used by `--gpu-api=d3d11`): hardened
  refresh-rate estimation, re-anchored vsync deadlines, stabilized base-vsync
  drift, confirmed present delays taken from DXGI frame statistics,
  recalibration when `GetLastPresentCount` stalls, unstable-clock (VRR)
  detection with an actionable warning, and player-side confirmed-vsync drift
  smoothing that counts confirmed skips. `--d3d12-sync-interval=1..4`
  deliberately creates the swapchain without `ALLOW_TEARING` so
  `--video-sync=display-resample` gets a fixed VBlank clock; interval 0 stays
  the explicit tearing/VRR opt-in and is never selected automatically.

**Hardware decoding**

- **Zero-copy D3D12VA** (`--hwdec=d3d12va`): NV12/P010/P012 decode surfaces are
  wrapped as libplacebo external textures on the renderer's own
  `ID3D12Device` and handed over through queue fences (decode queue signals,
  DIRECT queue waits) as `ALLOW_SIMULTANEOUS_ACCESS` resources, so the native
  path has no CPU download and no `CopyTextureRegion`. `d3d12va-copy` remains a
  separate fallback, never a replacement. Versioned FFmpeg frame-API support
  spans libavutil 58.36 through 60.12+ (mpv-owned external texture pool →
  legacy `AVD3D12VAFramesContext.flags` → `resource_flags` plus texture-array
  slice metadata).
- **Zero-copy D3D11VA on the D3D12 renderer** (`--hwdec=d3d11va`): decoding
  runs on a native D3D11 device created on the renderer's own adapter (D3D11On12
  cannot decode video), the decode surfaces are created as shared textures
  (`D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE`) and
  opened directly on the D3D12 device once per pool surface, and two shared
  fences with per-frame/per-surface values synchronize decode and render - the
  same protocol as the D3D12VA path, added to FFmpeg's d3d11va by a maintained
  patch (`prepare_ffmpeg_d3d11va_sync` in `build-release.py`) and driven by
  `video/out/d3d12/hwdec_d3d11va.c`. No CPU download, no GPU copy; `d3d11vpp`
  hardware deinterlacing participates in the same fence protocol. Requires the
  same adapter (LUID) for decode and render; WARP and adapter mismatches keep
  the previous copy fallback with a log line.
- **FFmpeg 9.0.2 with two guarded D3D12VA fixes**, applied by the build script
  to the pinned GStreamer Meson port: MPEG-2 open-GOP reference retention
  (block corruption) and the reference-only decode-slot fix that corrupted AV1
  pictures and aborted hardware decoding on drivers requiring
  `REFERENCE_ONLY` allocations (e.g. Radeon RX 9070 XT).
  `TOOLS/feature-parity.py` keeps an explicit allowlist for codecs removed in
  FFmpeg 9.0 (sonic, v308, v408, v410).

**Deinterlacing**

- **GPU deinterlacing for D3D12VA frames** (`--deinterlace=auto|yes` inserting
  `--vf=d3d12vpp`, `video/filter/d3d12_vpp.c`,
  `video/filter/d3d12_deinterlace.c`): native D3D12 VIDEO_PROCESS temporal
  CUSTOM when the driver supports the exact format/color tuple and reports a
  temporal mode with at most 8 past and 8 future references, otherwise GPU
  BWDIF on the same device. One progressive frame per field (25i → 50p,
  30000/1001 → 60000/1001), following TFF/BFF metadata and
  `--deinterlace-field-parity`, preserving NV12/P010/P012 precision, with no
  bob and no CPU-download fallback. Progressive frames pass through, missing
  native references at stream boundaries fall back to BWDIF, and a supported
  native deinterlacer adds a VIDEO_PROCESS queue to the device. The compiled
  default stays `no`; the shipped configuration enables `--deinterlace=auto`,
  and manual visual/performance acceptance on real interlaced clips is still
  pending. `auto` inserts immediately on the first decoder-flagged frame and
  releases only after 120 consecutive unflagged frames
  (`filters/deint_auto.c`), so a misflagged frame or a progressive shot cannot
  lock a stream into field-rate output. Detection is metadata-only: encoders
  that lie about interlacing, remuxes without flags, telecined film and hybrid
  film/video sources are not detected - force `--deinterlace=yes` or an
  explicit `--vf=d3d12vpp` for those.

**Color and HDR**

- **HDR peak detection rework**: wall-clock rise/fall rate limits
  (`--hdr-peak-rise-rate`, `--hdr-peak-fall-rate`) bound how fast the tone
  curve may move between scene cuts regardless of source frame rate, and
  coarse spatial scene-cut confirmation (`--hdr-scene-cut-spatial`) keeps
  flashes, fades and explosions from snapping the detected values (the
  compiled defaults leave both limits off; the shipped configuration enables
  them). The histogram is recorded in the renderer's POST phase from the
  full-resolution composite and consumed asynchronously, so the readback never
  blocks the present path; the earlier synchronous pre-deband path cost 12-18
  ms per frame and collapsed 8K60 playback.
- **Tone-mapping stability**: the detected peak is primed on reset and
  integrated at the rate limit, so seeks and brightness jumps no longer
  overshoot before settling.
- **`--sdr-in-hdr-transfer=auto|gamma2.2|srgb|keep`**: chooses the transfer
  function SDR sources are decoded with while the desktop runs in HDR, where
  pass-through is impossible and the tagged curve is not necessarily the best
  one.
- **`--video-range-conversion=no|full-to-limited|limited-to-full|limited-to-full-2x`**
  (Shift+L cycles in the shipped `input.conf`): an extra RGB level conversion after source decoding and
  before scaling, color management and subtitle blending, for both `--vo=gpu`
  and `--vo=gpu-next` including native D3D12VA, for content with compression
  or expansion baked in.
- **EWA/Jinc anti-ringing for linear HDR and signed RGB**: normalized in the
  fork's libplacebo sampling code instead of inheriting the SDR assumptions, so
  HDR downscaling no longer produces false fine detail, brightness bias or
  non-finite pixels. Normalized SDR keeps upstream behavior.

**Timing, startup and profiling**

- **Startup prefill** (`--video-start-prefill=auto|yes|no`,
  `--video-start-prefill-wait`): waits for the VO's requested frame queue
  before the first present in display-sync modes that request more than two
  frames, moving shader compilation and interpolation warmup ahead of playback
  so the opening seconds no longer drop frames. Ordinary seeks are unaffected,
  and the initial audio-device A/V correction is treated as warmup instead of
  counting as a mistimed frame. The compiled default stays off; the shipped
  configuration enables `auto` with a 0.25 s bound.
- **Render hand-off**: two-phase frame prepare with its own frame references,
  prepared-frame resource reuse, a bounded decode wait during warmup, and
  removal of the ahead-prepare stalls that used to empty the present queue.
- **`--perfprofiling=yes`** (off by default, opt-in): timestamped
  `perfprofiling/<timestamp>/` folders next to the binary containing
  `frames.tsv`, `events.jsonl` and `summary.txt` - render phases, present
  breakdown (including managed-VRR pacing waits), hwdec readiness, vsync
  feedback and DXGI statistics. The producer only copies records into a ring
  buffer, a below-normal-priority thread does the I/O, and a full ring drops
  records, so profiling cannot stall the VO thread. Available for both `d3d12`
  and `d3d11`.
- **New properties and overlay rows**: `display-vrr-active`, plus VRR and
  range-conversion rows in `player/lua/stats.lua` and
  `TOOLS/lua/d3d12-stats-overlay.lua`.
- **Native compute-group limit**: the D3D12 backend advertises the platform's
  1024 threads per group so libplacebo can size polar-scaler tiles for it, and
  the backend's own test fails if the limit is silently reduced.

### Build, test and release tooling (mpv fork)

- `TOOLS/d3d12-acceptance.py`: WARP (software, deterministic synthetic source,
  CI-safe) and hardware acceptance matrix over real mpv playback, plus timed
  benchmark profiles. It injects `etc/mpv-d3d12.conf` into every case and
  guards both the shipped file and the vanilla compiled-in defaults.
- `TOOLS/lua/d3d12-benchmark.lua`: warmup-baselined five-minute runs with
  fresh/redraw GPU histories, per-pass distributions and the
  `p95_frame_interval_ratio < 0.8` gate.
- Meson unit tests added by the fork: `aspect`, `dxgi_vsync`,
  `dxgi_present_sync`, `d3d12_vrr`, `w32_edid`, `deinterlace_queue`,
  `gpu_deinterlace`, `gpu_range_conversion`, `gpu_scaling` (SDR and HDR
  downscaling pixels), `ffmpeg_d3d12_mpeg2`,
  `ffmpeg_d3d12_reference_only`, `doc-defaults`, and patch-drift tests for the
  FFmpeg and AOM source patches.
- `build-release.py`: pinned subprojects, guarded FFmpeg/AOM source patches,
  static-CRT setup, packaging and acceptance orchestration;
  `TOOLS/dev-shell.ps1` / `TOOLS/enter-dev-shell.ps1` expose the same
  toolchain environment to single commands and interactive shells.
- `TOOLS/simulate-ci.ps1`: replicates the release workflow against a fresh
  clone of a tag (build, Windows tests, WARP acceptance, packaging), so the
  rarely used fallback workflow cannot silently drift.
- `.github/workflows/release-on-merge.yml`: the hand-dispatched fallback -
  Windows release builds on GitHub-hosted runner images
  (`windows-2025-vs2026`, billing Actions minutes, which is why it is not the
  default) with pinned LLVM/Meson/FFmpeg/vulkan-loader revisions, checkout of
  the libplacebo fork, license texts, and stable-vs-prerelease tag handling.
- Docs added by the fork: `DOCS/d3d12.md` (renderer, sync/VRR, deinterlacing,
  acceptance, profiling, copy audit), `DOCS/release-build.md`,
  `THIRD-PARTY-NOTICES.md`, `CHANGELOG.md`, `AGENTS.md` and `llm-wiki/`.

### libplacebo fork

Upstream libplacebo supports Vulkan, OpenGL and Direct3D 11. The fork adds a
Direct3D 12 backend and the renderer extensions the mpv side builds on
(`d3d12` vs `videolan/libplacebo` master).

- **Native D3D12 backend** (`src/d3d12/`, public API
  `src/include/libplacebo/d3d12.h`): device and context creation
  (`pl_d3d12_create`, `pl_d3d12_get`, adapter/feature-level/WARP parameters),
  the `pl_gpu` implementation (buffers, textures, clears, blits, passes,
  descriptors, `pl_d3d12_record_bufs`), and GPU limits at the native
  1024-threads-per-group ceiling.
- **DXGI swapchain** (`src/d3d12/swapchain.c`): `FLIP_DISCARD` swapchains for
  HWND, CoreWindow and DirectComposition, `DXGI_COLOR_SPACE_*` selection for
  scRGB (G10 P709), HDR10 (G2084 P2020) and gamma 2.2 BT.2020, the frame-latency
  waitable object, `ALLOW_TEARING` present with
  `pl_d3d12_swapchain_set_sync_interval`, and color-configuration re-application
  only when it actually changes.
- **Zero-copy interop**: `pl_d3d12_wrap` / `pl_d3d12_unwrap` create and unwrap
  libplacebo textures around external `ID3D12Resource`s, and
  `pl_d3d12_release_params` carries an external fence the backend must wait for
  (`pl_tex_poll` reflects it). This is what makes the mpv side's D3D12VA
  mapping copy-free.
- **Split render prepare**: `pl_render_image_prepare` with
  `PL_PREPARE_FULL|PRE|POST|PEAK` phases and `pl_renderer_flush_frames`, so a
  client can pre-stage the composite, defer downscaling and tone mapping to the
  redraw, and record the peak histogram separately - which removes the
  ahead-prepare stalls in mpv. Prepared frame resources are reused and the
  pre-stage composite texture is pooled.
- **HDR peak detection rework**: `pl_peak_detect_params` gains `rise_rate`,
  `fall_rate` and `scene_cut_spatial`, the histogram is recorded ahead of the
  flip and consumed asynchronously (no present-path drain), detection is primed
  on reset, and a raw-texture variant of `pl_shader_detect_peak` supports the
  early-plane path.
- **Polar/EWA scaling**: polar EWA scaling made resize-independent with a
  cached DXBC pipeline, oversized polar downscales split across dispatches, and
  polar anti-ringing normalized for HDR and signed RGB inputs.
- **D3D12 correctness fixes**: stop recording work after a failed resource
  transition, preserve aspect across HWND resize transitions, batch texture
  upload callbacks into the open command list, and report external release
  waits through `pl_tex_poll`.
- **Shaders and utilities**: colorspace shader generator and sampling rework
  (RGB level conversion, polar anti-ringing, the peak-detection kernel),
  `pl_queue_push` returning the stable per-frame signature that
  `pl_frame_mix.signatures` reports so clients can key per-frame caches with
  it, and the `d3d12` Meson feature option (`-Dd3d12=auto|enabled|disabled`).
- **Tests**: `src/tests/d3d12.c` runs on a WARP device - swapchain creation,
  resize, scaling and color-space selection, tearing-flag behaviour, descriptor
  arenas, streaming uploads, shader tests, shared fences, zero-copy
  `pl_d3d12_wrap` (planes, fences, texture arrays) and an imported context -
  and asserts the native compute-group limit; plus extended `gpu_tests`
  coverage. A fork notice in the upstream README documents the branch model and
  build switch.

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

Release archives also carry **`mpv\input.conf`**
([`etc/input-d3d12.conf`](etc/input-d3d12.conf), same config layer). It binds
the mouse wheel to volume (also the default of current mpv) and Shift+L to cycling
`--video-range-conversion`, instead of mpv's infinite loop toggle. A user `input.conf`
overrides it, and removing it restores mpv's built-in bindings;
`test/test_shipped_input.py` pins the binding set.

The global `mpv\` layer is used only in the default configuration. A
`portable_config` directory next to `mpv.exe`, or setting `MPV_HOME` /
`--config-dir`, replaces that layer, so the shipped `mpv.conf` and
`input.conf` are not loaded in those modes; users needing them must load them
explicitly.

Subtitles use libass with **DirectWrite** (GDI fallback) and no fontconfig:
HarfBuzz, FriBidi and libunibreak are linked, so shaping, bidi and line breaking
are complete, and extra fonts work through `mpv\fonts\`/`--sub-fonts-dir` and
`mpv\subfont.ttf`. A `fonts.conf` has no effect in this build, and
`--sub-font-provider=fontconfig` cannot be satisfied - leave it at `auto`.

Target invocation (the shipped configuration sets the same options; the
explicit `--gpu-context=d3d12` is redundant there, because `--gpu-api=d3d12`
already makes the explicit-only D3D12 context probe-able):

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
python build-release.py --release                                # publishable release assets
.\TOOLS\dev-shell.ps1 ninja -C build mpv.exe mpv.com             # incremental rebuild
```

See [DOCS/release-build.md](DOCS/release-build.md) for toolchain details and
the release tag scheme. The checkouts under `subprojects/` are independent
repositories, not part of this one; `TOOLS/subproject-git.py` fetches and
updates them, and routes their pushes to local mirrors so nothing can land in an
upstream project by accident - see
[Subproject checkouts](DOCS/release-build.md#subproject-checkouts).

## Testing

[`TOOLS/d3d12-acceptance.py`](TOOLS/d3d12-acceptance.py) drives a WARP
(software) and hardware acceptance matrix plus timed benchmark profiles. It
injects `etc/mpv-d3d12.conf` into every case and guards both the shipped file
(`shipped_default_errors`) and the vanilla compiled-in defaults
(`vanilla_default_errors`). Acceptance rule: after warmup, 0 output drops /
vo-delayed / mistimed frames at sync-interval 1 with audio and the stats
overlay active; GPU P95 below 80 % of the frame budget. See
[DOCS/d3d12.md](DOCS/d3d12.md).

### Validation status

Automated coverage is the Meson unit tests plus the WARP acceptance matrix that
`python build-release.py --release` runs for every release. Both use software
rendering and a simulated display, so they say nothing about a particular monitor or
graphics driver. Everything below behaves as described further up, but the automated checks only reach part of the
way, so treat it as new rather than settled:

- **VRR under CPU load** (`--d3d12-vrr=auto`): the verification and the pacing are
  tested with a simulated display and made-up delays (`test/display_sim.c`), but not
  yet on a physical VRR display.
- **Pause refresh** (`--d3d12-vrr-pause-refresh`): the eligibility gate is unit
  tested (`test/d3d12_vrr.c`); the re-present cadence is logged, but the panel
  rate it actually reaches is unverified on a physical VRR display.
- **Hardware deinterlacing** (`--deinterlace=auto|yes`, `--vf=d3d12vpp`): the
  queue model, the 120-frame release hysteresis and the GPU BWDIF path are
  covered; the temporal-native video-processor path and sustained playback
  performance are not, and manual visual acceptance on real interlaced clips is
  pending.
- **Zero-copy d3d11va interop**: no automated end-to-end check covers it.
  Manual RTX 5070 sessions recorded in the wiki confirmed hardware decoding,
  deinterlacing and the fence protocol, with a pixel-identical screenshot and
  per-texture handle cache. Long-run playback, seeks, resolution changes, HDR,
  production-size 8K/30-slice probes and the copy audit in
  [DOCS/d3d12.md](DOCS/d3d12.md) remain pending, as does the 17-versus-16
  current-frame overlap proof.
- **Overloaded GPUs, A/V offset after start and seek, early HDR peak detection
  and live resizing** (new in 0.4): checked with unit tests, simulation and WARP
  only as far as those reach; validation by playback on real hardware, with and
  without VRR, is still pending.
- **Late-frame mode, resize/pause/resume timing and the VRR fallbacks when
  unfocused or refused** (fixed in 0.5): checked with unit tests, simulation and
  WARP only as far as those reach; validation by playback on real hardware, with
  and without VRR, is still pending.
- **Catching up after a missed refresh, display-sync without DXGI statistics, and
  HDR peak detection on a busy GPU** (fixed in 0.6): checked with unit tests and WARP
  only as far as those reach; validation by playback on real hardware is still
  pending. The limit for windows that can't be shown was not tested on Wayland.
- **HDR peak rate limits and spatial scene-cut confirmation**: implemented and
  guarded by the documented-default and compiled-default checks only - no
  behavior test yet, manual hardware verification pending.
- **`--perfprofiling`**: options and defaults are guarded like any other
  option; no playback or VRR profiling run has been recorded yet.

Reports for these are useful as context for a pull request; see
[Upstream & contributing](#upstream--contributing).

## Scope & limitations

- Version-1 scope: one D3D12 DIRECT queue for libplacebo graphics, compute and
  transfers (FFmpeg owns a separate VIDEO_DECODE queue on the same device;
  eligible native deinterlacing adds a VIDEO_PROCESS queue). Async
  compute/copy queues, cross-adapter, protected content, Agility SDK and DXC
  are deliberately out of scope: `--d3d12-dxil=yes` only reproduces the
  rejected HLSL SM 6.0/DXIL comparison, since that path is not implemented and
  fails pass creation with an explicit error instead of compiling DXBC.
- The D3D12 path is Windows-only. Other platforms are not validated and may
  require the fork's libplacebo and build scripts; shared fork options can
  affect them too. Fork issues belong in a pull request here, not upstream.
- Shader Model 5.1 FP32 arithmetic; FP16 (`rgb16hf`/`rgba16hf`) intermediate
  storage with dithering only at final quantization — precision is never
  reduced as a performance workaround.

## Upstream & contributing

This is a downstream fork: `master` tracks `mpv-player/mpv` and `d3d12` is
rebased onto it in batches (the current base is stated under the branch model
above); the libplacebo fork follows the same model against
`videolan/libplacebo`. Upstream submissions belong to the upstream projects.

- **Pull requests are the supported way in.** They are reviewed on a best-effort
  basis whatever their size - a fix, a feature, a docs correction. Keep them
  focused and say what you tested.
- **Bug reports are not processed.** Filing one is fine as context for a patch,
  but nobody here will reproduce, diagnose or fix it for you. If you want a bug
  fixed, fix it yourself and send the pull request; a report that arrives with a
  patch is reviewed like any other patch.
- **Feature work is accepted when it is good** - including finishing unfinished
  areas such as frame generation (`--frame-gen`): clean, tested, honest about
  its limits, not a hack. Open an issue or a draft pull request before starting
  something large.
- **Upstream bugs go upstream**: `mpv-player/mpv` or `videolan/libplacebo`. This
  fork tracks `master` and does not carry fixes for arbitrary upstream defects.
- **Security issues**: follow [SECURITY.md](SECURITY.md); do not open a public
  issue for them.

The full rules - commit style, licensing, AI/LLM disclosure - are in
[DOCS/contribute.md](DOCS/contribute.md).

## License

mpv is **GPL-2.0-or-later** (`LICENSE.GPL`, `LICENSE.LGPL`). The release bundle
is effectively **GPL-3.0-or-later** (FFmpeg built `gpl=enabled,
version3=enabled`; x265 and rubberband are GPL-2.0-or-later); libplacebo is
**LGPL-2.1-or-later**; srt/subrandr are MPL-2.0. See
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for the full verified component
inventory. Corresponding source: this repository plus `build-release.py`
(pinned dependency revisions) and the libplacebo fork.
