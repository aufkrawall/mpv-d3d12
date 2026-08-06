# ML frame generation

**Status (2026-08-06): phases 0-1 landed, no network yet.** The synthesis plumbing
works end to end - `--frame-gen=blend` synthesizes on the display grid and presents
through the ordinary render path - but the only synthesizer is a linear blend, which
creates no new motion. Phases 2-6 (the DXIL tensor runtime and the actual network) are
still design.

Numbers marked *(est.)* are models, not measurements. The "Measured" section below is
real.

## Goal

Raise the *video* frame rate with a learned interpolator, as a replacement for -
not an addition to - `--interpolation`/`tscale`. Existing tscale only redistributes
existing frames onto the vsync grid; it cannot create motion. Requirements from the
user:

- must look good (ML, not block MEMC);
- cross-vendor, D3D12-native, bleeding edge where that is the technically best answer;
- entirely GPU-side, no CPU thread may block the present path;
- perfect refresh-rate match without stacking mpv's `--interpolation` on top;
- 2x/3x/4x style controls, quality tiers for different GPU classes;
- SDR + HDR + every format mpv can play;
- ideally everything statically linked inside `mpv.exe`.

Non-goals for this series: training our own network, async compute/copy queues
(the single-DIRECT-queue invariant stays), VRR-mode frame generation beyond what
falls out for free, motion-vector-driven game-style frame generation.

## Decision record: which ML API

Researched 2026-08-06. The obvious candidates are all wrong, for concrete reasons:

| Candidate | Verdict | Why |
| --- | --- | --- |
| **Cooperative Vectors** (`dx::linalg`, SM6.9) | **Rejected** | Deprecated by Microsoft. Retail SM6.9 (Agility SDK 1.619, 2026-02-26, DXC 1.9.2602.16) shipped Long Vectors, mandatory 16/64-bit ops, mandatory wave ops and DXR 1.2 - but *not* the matrix intrinsics. Superseded before it shipped. |
| **LinAlg Matrix** (SM6.10) | **Deferred** (phase 6) | The real successor, subsumes WaveMMA + CoopVec. Preview only: Agility SDK 1.720.1-preview, DXC 1.10.2605.2, shipping drivers on AMD RX 9000 only, NVIDIA via devrel, Intel "planned". Also needs the Agility redist DLL, which breaks the single-static-exe goal. |
| **DirectML** | **Rejected as primary**, measured as a comparison backend in phase 1 | In maintenance mode, deprecated at Build 2025. Genuinely attractive on two axes though: `DirectML.dll` is an inbox OS component (nothing to ship) and it reaches tensor cores/XMX through vendor metacommands. Records into a caller-supplied `ID3D12GraphicsCommandList` on our own queue, so it does satisfy the no-CPU-block rule. Building a load-bearing new feature on a deprecated runtime is the problem, not the mechanics. |
| **Windows ML / ONNX Runtime** | **Rejected** | CPU-side session object, its own queue and scheduling, per-inference CPU work. Structurally violates "no CPU thread may block". |
| **Vendor SDKs** (DLSS-FG, NVOFA, FSR) | **Rejected** | Not cross-vendor; DLSS-FG and FSR-FG want engine motion vectors that do not exist for decoded video. |
| **libplacebo's existing shader path** | **Rejected** | `d3d12/gpu_pass.c:24-26` compiles `cs_5_1` DXBC via `D3DCompile` (`d3d12/gpu.c:595-615`). SM5.1 has no native fp16, no wave ops, no DP4a, no matrix path. fp32 SIMT only - roughly 3-5x off the budget *(est.)*. |

**Chosen: hand-written DXIL compute at SM 6.6**, native `half` (`-enable-16bit-types`,
SM6.2), wave intrinsics (SM6.0), optional `dot4add_i8packed` int8 (SM6.4). Retail for
years, universally supported on every target arch, and - decisively - the shaders are
*fixed*, unlike libplacebo's generated ones, so **the DXIL is compiled at build time and
embedded in the binary**:

- no `dxcompiler.dll`/`dxil.dll` at runtime, no Agility SDK, single static `mpv.exe`;
- no shader-compile hitch during playback;
- build-time only dependency, already present: `dxc.exe` 1.8.2502.11 + `dxil.dll` in
  `C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\` (verified 2026-08-06).

The tensor-op layer is an interface with swappable backends so LinAlg can be dropped in
when it goes retail without touching the network graph or the pacing code.

### Consequence for Blackwell

Without LinAlg we cannot address tensor cores from HLSL at all, so on a 5090 the baseline
backend is fp16 SIMT + wave ops. That is the *correct* v1 trade (ships statically, works
on every vendor), but it leaves roughly an order of magnitude of Blackwell throughput
unused. Phase 6 exists specifically to recover it. "Blackwell first-class" in v1 means
arch-tuned tile shapes, wave32 scheduling, and `half2` packing - not tensor cores.

## Pipeline placement

Insert between the fork's existing `PL_PREPARE_PRE` and `PL_PREPARE_POST` phases
(`subprojects/libplacebo/src/renderer.c:4083` `render_frame_cached`).

```
decode -> map -> [PRE: pass_read_image]  -> pre_tex (source res, YUV repr, source TRC)
                          |
                          +-- FG: synth(pre_tex[t0], pre_tex[t1], phase) -> synth_tex
                          |
                 [POST: pass_scale_main -> pass_convert_colors -> tone map -> overlays]
                          |
                 [mixer bypassed] -> pass_output_target (dither, present)
```

Why PRE and not anywhere else:

- **Identical provenance.** Real and synthetic frames both come out of the same
  `pass_read_image`, so deband, chroma upscaling and color decoding are bit-identical
  for both. No alternating-frame flicker in flat gradients - the single biggest quality
  hazard of any other placement.
- **Every format for free.** `pass_read_image` has already normalized planar/semi-planar,
  8/10/12-bit, hwdec and software frames into one texture. FG never sees a pixel format.
- **HDR for free.** PRE output is *not* linearized (`pass_convert_colors` runs in POST),
  so HDR arrives PQ- or HLG-encoded: bounded 0-1 and roughly perceptual, which is the
  distribution the network expects. No HDR special case, no per-frame peak dependency.
- **Subtitles stay sharp.** `draw_overlays()` runs at the end of POST
  (`renderer.c:4238`), so `--blend-subtitles=video` overlays are baked into the cached
  FBO. Interpolating there would warp subtitles between frames. PRE is upstream of it.
- **Cost scales with source resolution**, which is the smaller side in the common
  1080p-on-4K case.

PRE output is still in the source `repr` (usually YUV, recorded in `f->pre_repr`), so the
net's preprocessing does an exact YUV->RGB matrix (from `pre_repr`) on entry and the
inverse on exit. One matrix multiply, exact, no retraining implication.

`--frame-gen-stage=auto` picks POST instead when the target rect is smaller than the
source (downscaling), where POST is cheaper; `auto` compares pixel counts. POST-stage
disables itself when `blend-subtitles=video` is active.

### Required libplacebo change

`rr->pre_tex` is deliberately a **single shared texture** - the comment at
`renderer.c:4109` states that a cached frame's PRE result is only valid while it owns it,
and anything else falls back to the full pipeline. FG needs at least two live
simultaneously (t0, t1) plus the synthesized one. `pre_tex` becomes a small
signature-keyed pool (size = lookahead + 2), with the same invalidation rules on geometry
or format change. This is the one unavoidable structural change to the renderer.

New public surface in libplacebo:

```c
enum pl_synth_stage { PL_SYNTH_PRE, PL_SYNTH_POST };

struct pl_frame_synth {
    // Replaces the linear frame mixer. Returns false to fall back to
    // presenting `args->nearest` unchanged.
    bool (*synth)(void *priv, const struct pl_synth_args *args);
    void *priv;
    enum pl_synth_stage stage;
};
// in struct pl_render_params: const struct pl_frame_synth *frame_synth;
```

`pl_synth_args` carries the two endpoint textures, their `pl_color_repr`/`pl_color_space`/
rects, the normalized timestep in [0,1], the destination texture, and the signature of the
nearest real frame. When `frame_synth` is set, `frame_mixer` is ignored.

## Pacing model

This is the answer to "how do we perfectly match the monitor refresh rate".

**Never synthesize at a multiple of the video frame rate. Always synthesize on the display
grid.** mpv already hands the VO the exact source timestamp it wants an image for at each
vsync: `frame->ideal_frame_vsync`, advanced by `ideal_frame_vsync_duration` per vsync at
`video/out/vo.c:1031`, consumed as `qparams.pts = frame->current->pts + pts_offset` at
`video/out/vo_gpu_next.c:1843`. That value *is* the interpolation timestep. No new timing
machinery, and the result lands exactly on the vsync by construction, so `--interpolation`
becomes redundant and is force-disabled (`params.frame_mixer = NULL`) whenever FG is
active.

**The 2x/3x/4x control is a cap on the synthesis ratio, implemented as vsync repeat.**
Present each synthesized frame for `k` vsyncs, choosing the smallest `k` such that
`refresh / (k * source_fps) <= max_ratio` and the GPU budget holds.

**The grouping must be anchored in display time, not per source frame.** Quantizing the
interpolation phase within each source frame restarts the grid at every frame boundary,
which puts the synthesized image at an irregular offset - a non-uniform cadence, i.e.
exactly the judder this model exists to remove. This was implemented the wrong way first
and the measurement caught it (28 synth/s where a clean fraction was predicted).
`pl_frame_synth` therefore carries a `vsync_index` supplied by the caller; mpv ticks it
once per presented vsync, excluding out-of-band redraws. Verified cadence: **144 / 72 /
48** unique images per second for k = 1 / 2 / 3, exactly.

Because the vsyncs inside a group present the *same* image, the cap is a cost knob and
not only a smoothness knob - the POST pipeline runs once per group. Measured at
effective 4K60 on a 5090: `rnd` 288 us baseline, 799 us uncapped, **442 us at
`max-ratio=2`**.

Achievable ratios are the discrete set `refresh / (k * source_fps)`, so a cap of 2.0 on
a grid that can offer 2.4x yields 1.2x, not 2.0x. That is inherent to staying on the
display grid; the option documents it rather than hiding it.

| Video | Display | k | Output | Ratio |
| --- | --- | --- | --- | --- |
| 24 | 144 | 1 | 144 | 6x |
| 24 | 144 | 2 | 72 | 3x |
| 24 | 144 | 3 | 48 | 2x |
| 30 | 144 | 2 | 72 | 2.4x |
| 60 | 144 | 1 | 144 | 2.4x |

Every one of those is perfectly paced - a uniform k-vsync cadence with zero judder and no
blending. `k` may change at frame boundaries (governor, below) with no pacing disturbance,
only a smoothness step. Repeats are nearly free: libplacebo's existing single-frame cache
(`cache_frame` / `skip_caching_single_frame` in `vo_gpu_next.c:1487`) already handles
redrawing the same frame across vsyncs.

**Real-frame passthrough.** When the requested phase is within `epsilon` of a real frame's
pts, present the real frame and skip the network entirely. This reuses
`--interpolation-threshold` semantics, saves GPU on the exact-match cases (60 fps on
120 Hz alternates real/synthetic), and guarantees FG can never degrade a frame that needed
no synthesis.

**Latency.** FG needs the *next* source frame before it can synthesize, so display lags
audio by one source frame duration (41.7 ms at 24 fps). This is the same structural
lookahead `--interpolation` already needs, so mpv's existing A/V accounting covers it;
`vo_set_queue_params` (`vo_gpu_next.c:3367`) requests >= 3. Combined with the shipped
`swapchain-depth=6` (~42 ms at 144 Hz, see `d3d12-sync.md`) total input-to-photon for
seeks and OSD reaches ~85 ms. Recommend depth 2-3 when FG is on; the depth-2 path must
work anyway per project constraint.

## Execution model (GPU-only)

The single DIRECT queue is what makes this tractable: **same queue means in-order
execution, so ordering against libplacebo's work is free** - no cross-queue fences, no
semaphores, no CPU waits.

Established seam, already proven by the d3d12va decode path
(`video/out/d3d12/hwdec_d3d12va.c`):

1. `pl_d3d12_get(gpu)` -> `ID3D12Device` + the DIRECT `ID3D12CommandQueue`.
2. `pl_d3d12_hold_ex(pre_tex, .state = NON_PIXEL_SHADER_RESOURCE, .signal = fg_fence)` -
   submits libplacebo's pending work plus the transition and a fence signal, without
   blocking the CPU.
3. FG records its own command list (own allocator ring, own shader-visible descriptor
   heap, own compute root signature) and executes it on the same queue.
4. `pl_d3d12_release_ex(synth_tex, .state = ..., .wait = {fg_fence, value})` - the queue
   waits GPU-side; the CPU never does.

FG owns:

- N command allocators (ring, one per in-flight output frame) + one command list;
- one CBV/SRV/UAV shader-visible heap, sub-allocated per dispatch;
- weight buffers in a DEFAULT heap, uploaded once at init;
- activation scratch as **placed resources inside one pre-sized heap** - no allocations
  during playback, no residency churn;
- a timestamp query heap + readback ring, **polled non-blockingly**: only entries whose
  fence value is already past `GetCompletedValue()` are read. Never `SetEventOnCompletion`,
  never a wait. Same discipline as the async peak-detection readback the fork already
  ships (`d3d12-sync.md`, "Decode pipelining").

Zero readbacks in the render path. Zero CPU-side per-dispatch work beyond recording.
PSO creation happens at init/reconfig only, inside the existing startup prefill window
(`--video-start-prefill`, see `d3d12-sync.md`).

## Tensor-op layer

```c
struct fg_tensor_ops {
    const char *name;
    bool (*probe)(ID3D12Device *dev, struct fg_caps *out);
    bool (*init)(struct fg_ctx *ctx, const struct fg_model *model);
    void (*conv2d)(struct fg_ctx *, const struct fg_conv_args *);   // + fused activation
    void (*resize)(struct fg_ctx *, const struct fg_resize_args *);
    void (*warp)(struct fg_ctx *, const struct fg_warp_args *);     // backward warp
    void (*blend)(struct fg_ctx *, const struct fg_blend_args *);
    void (*elementwise)(struct fg_ctx *, const struct fg_ew_args *);
};
```

Backends:

- **`fg_ops_dxil` (v1, always available).** Implicit-GEMM convolutions: each thread group
  computes a tile of (output channels x spatial positions), weights staged in
  groupshared, `half2` packed MADs, wave reductions for the channel dot products.
  Offline-compiled variant matrix over {wave32, wave64} x {tile shapes} x {fp16, int8},
  selected at runtime from vendor/arch:
  - Blackwell / Ada: wave32, large tiles, high occupancy, `half2`;
  - RDNA3 / RDNA4: wave32 preferred, LDS-heavy tiles;
  - Battlemage / Alchemist: wave32, narrower tiles (smaller LDS budget).
  Older architectures (Turing, Ampere, RDNA2) run the generic wave32 fp16 variant - they
  work, they are simply not tuned.
- **`fg_ops_linalg` (phase 6, opt-in).** SM6.10 `dx::linalg`. Probed via
  `ID3D12DevicePreview::CheckFeatureSupport(D3D12_FEATURE_LINEAR_ALGEBRA_SUPPORT)`.
  Weights converted at *init* (not build time) with `ConvertLinearAlgebraMatrix` into
  `MUL_OPTIMAL`, because that layout is device-specific. Requires the user to place the
  Agility redist next to `mpv.exe`; the default zip stays a single static exe.
- **`fg_ops_dml` (phase 1 measurement only).** DirectML graph on the inbox DLL, kept
  behind `--frame-gen-backend=dml`, purely so the fp16-SIMT-vs-tensor gap is measured
  rather than assumed. Dropped from the ship set unless it wins by a wide margin.

## Model

**Practical-RIFE 4.25 / 4.26 class.** MIT for both code *and* weights (verified
2026-08-06), and - decisively - RIFE v4.x is **arbitrary-timestep**: the phase is an input
channel, so it synthesizes at any t in [0,1]. That is exactly what display-locked pacing
needs; fixed-2x architectures cannot do it at all.

Shipping:

- weights fetched at build time via a Meson wrap (`subprojects/rife-weights.wrap`, source
  URL + hash, offline-buildable from `packagecache` - consistent with how every other
  dependency in this tree is handled);
- `TOOLS/fg-convert-model.py` converts to a compact fp16 blob (magic + version + layer
  table + planar weights) and emits a generated `.c` array;
- **linked into `mpv.exe`** - `4.25.lite` ~10 MB, `4.25` ~20 MB fp16. Meets the
  single-static-exe goal.
- `--frame-gen-model=<path>` loads an external blob of the same format, so users can swap
  in anime-tuned models without a rebuild.
- The build also generates a **`tiny` synthetic model** (a few random-but-fixed layers) so
  WARP/CI can test the whole pipeline for correctness at 64x64 without shipping weights
  into CI.

Known quality risk: RIFE is trained on SDR sRGB-ish 8-bit; PRE-stage HDR input is
PQ/HLG-encoded, a different tone distribution. Mitigation is a fixed input normalization
per transfer curve (PQ -> approximately gamma-2.4-normalized, inverted on output),
exposed as `--frame-gen-input-norm=auto|none|<curve>` so it can be tuned against real HDR
material in phase 5. If quality still disappoints on HDR, the fallback is a per-transfer
model variant, not a pipeline change.

## Quality tiers and the budget governor

Static tiers (`--frame-gen-quality`):

| Tier | Model | Flow scale | Precision | Intended |
| --- | --- | --- | --- | --- |
| `low` | lite | 0.25 | int8 where safe | Battlemage, RDNA3 mid, laptop |
| `medium` | lite | 0.5 | fp16 | Ada/RDNA3 upper |
| `high` | full | 0.5 | fp16 | Blackwell, RDNA4 |
| `ultra` | full | 1.0 | fp16 | Blackwell + LinAlg (phase 6) |

Flow scale is RIFE's own pyramid scale: computing flow at reduced resolution and warping
at full resolution is what makes 4K tractable at all, and it is a quality knob, not a
resolution cut - the *output* is always full source resolution. This matters given the
project rule against trading resolution or precision for performance: we reduce the
*flow estimation* working scale, never the output.

**Governor.** Reads the FG timestamp ring (already non-blocking) plus libplacebo's
existing pass timers, maintains an EMA of FG GPU time, and compares against
`--frame-gen-budget` (default 0.5) times the frame budget from the D3D12 sync estimator
(`d3d12-sync.md`). Escalation ladder, applied only at source-frame boundaries, with
hysteresis and a rate limit:

1. increase `k` (lower output rate, always perfectly paced);
2. drop flow scale one step;
3. drop model tier;
4. disable synthesis, present real frames (never a stall, never a dropped vsync).

The governor decides on the CPU from data the GPU already produced asynchronously; it
never waits, and a stale decision only costs one frame of suboptimal smoothness. Every
transition is logged rate-limited at verbose, and the state is exported to
`--perfprofiling` (see below) so a field log can explain any smoothness change.

## Failure modes and fallbacks

| Condition | Behavior |
| --- | --- |
| Scene cut | Synthesize anyway, but the final blend shader **selects** between synth and nearest-real from a GPU-computed cut flag. GPU-side select, because the CPU cannot know the flag at record time without stalling. Reuses the spatial scene-cut machinery from `hdr-tonemapping.md`. |
| Seek / `pl_queue_reset` | Drop all FG state (endpoint textures, flow cache), present real frames until two valid endpoints exist. |
| Pause / `still` / redraw | FG off (matches existing `frame_mixer = NULL` on pause). |
| Last frame / EOF | No t1, present real. |
| Format or resolution change | Tear down and re-size activation heap; real frames meanwhile. |
| Device removal | FG resources rebuilt with the renderer; no separate recovery path. |
| Occluded / minimized | FG off. |
| Source fps >= refresh | FG off (nothing to gain). |
| `> --frame-gen-max-pixels` | FG off with one verbose line. 8K is out of budget on any current GPU and must not silently destroy pacing. |

## Options

All under `--frame-gen-`, gpu-next only, defaults chosen so that **nothing changes for
existing users until they opt in**:

```
--frame-gen=no|auto|yes                 (default no in v1)
--frame-gen-max-ratio=<1..8>            (default 3)
--frame-gen-quality=auto|low|medium|high|ultra   (default auto)
--frame-gen-model=lite|full|<path>      (default from quality tier)
--frame-gen-flow-scale=auto|1|0.5|0.25  (default auto)
--frame-gen-stage=auto|pre|post         (default auto)
--frame-gen-backend=auto|dxil|linalg|dml(default auto)
--frame-gen-precision=auto|fp16|int8    (default auto)
--frame-gen-budget=<0.1..0.9>           (default 0.5)
--frame-gen-threshold=<0..1>            (default 0.01, real-frame passthrough)
--frame-gen-max-pixels=<n>              (default 4096*2160)
--frame-gen-scene-cut=<0..1>            (default 0.15)
--frame-gen-debug-viz=no|flow|mask|cut|synth-only
```

`--frame-gen=yes` implies `--interpolation=no`; setting both explicitly is an error with
a clear message rather than a silent override. The shipped-defaults manifest
(`etc/mpv-d3d12.conf` + the compiled-in defaults, gated by `code_default_errors` in the
acceptance harness) is **not** changed in v1 - that decision waits for phase-5 hardware
numbers.

## Performance model

Frame budget: 6.94 ms at 144 Hz, 4.17 ms at 240 Hz; the project rule caps GPU P95 at 80 %
of it. FG gets `--frame-gen-budget` (default half) of that, alongside POST + output which
now run per *synthesized* frame rather than per source frame.

Order-of-magnitude *(est., to be replaced in phase 1)*: RIFE-4.x-lite is roughly
0.2-0.5 TFLOP per synthesized 1080p frame. A 5090 at ~100 TFLOP/s fp16 SIMT at 40-60 %
efficiency lands around 4-12 ms; a tensor path would be ~1-3 ms.

Honest reading of that: **display-locked 1080p FG at 144 Hz is borderline on a 5090 with
the SIMT backend**, which is exactly why `k` defaults to whatever the governor can
sustain rather than 1. Realistic expectation on the dev rig: 1080p at ratio 2-3, 4K at
ratio 2 with flow scale 0.25-0.5, 8K off. Phase 1 exists to make these numbers real
before the rest is built on them.

## Measured (2026-08-06, RTX 5090, 144 Hz)

Effective 4K60 (a 4K120 AV1 capture at `--speed=0.5`), 20 s runs, shipped D3D12
defaults, `--video-sync=display-resample`:

| | output drops | mistimed | `rnd` avg | `rnd` p95 |
| --- | --- | --- | --- | --- |
| `--frame-gen=no` | 21 | 11 | 288 us | 250 us |
| `--frame-gen=blend` | 15 | 15 | 799 us | 1000 us |

**The plumbing alone costs ~510 us average / ~750 us p95 at 4K on a 5090** - the extra
POST pass per synthesized frame plus a trivial blend shader, with no network at all.
Drops are within noise of baseline (both are dominated by startup).

The `--frame-gen` activity report decomposes it (132 synthesized frames/s of 144
vsyncs, the remainder passthrough within threshold):

| Component | 4K, RTX 5090 |
| --- | --- |
| synthesis dispatch (trivial blend) | **155 us** |
| extra POST per synthesized frame (EWA scale + tone map) | **~355 us** |

That split is the important one. The synthesis dispatch is what a network replaces and
grows; the POST cost is fixed overhead that exists no matter how cheap the network is,
because every synthesized frame is a new image that has to be scaled and tone mapped.
It is also the cost that `--frame-gen-max-ratio` / vsync repeat directly buys back.

Scaled to the RTX 5070 target (~29 % of a 5090's fp16 SIMT throughput) that is
**~1.7-2.6 ms of pure overhead**. Against a 120 Hz budget (8.33 ms, 80 % rule ->
6.7 ms) with EWA scaling and tone mapping already consuming part of it, the network's
own budget at 4K is roughly **2-3 ms**.

That single number constrains the architecture more than anything else in this
document: it rules out a full-resolution RIFE pyramid outright and forces the
low-resolution flow + tiny full-resolution fusion split. Phase 2 must be designed
against 2-3 ms at 4K, not against "RIFE is real-time at 1080p".

Do not measure added GPU work at native 4K120: the same clip is already saturated
without any new feature (35 output drops in 10 s), so differences are not attributable.

## Testing

- **Unit (`meson test`)**: a CPU reference implementation of the op set; GPU ops compared
  against it within fp16 tolerance. Pacing math (`k` selection, ratio cap, phase
  computation, passthrough threshold) tested as pure functions with no timing assumptions.
- **WARP acceptance** (`--mode warp`): the `tiny` synthetic model at 64x64. Cases:
  `frame-gen-plumbing` (identity synth callback, proves the pre_tex pool and mixer bypass
  without any ML), `frame-gen-tiny-correctness`, `frame-gen-passthrough` (asserts the net
  is *not* invoked when phase is within threshold), `frame-gen-scene-cut`,
  `frame-gen-disabled-paths` (pause/seek/EOF/format-change all present real frames),
  `frame-gen-interp-conflict` (the `--interpolation` conflict errors cleanly).
- **Hardware acceptance** (`--mode full --no-benchmarks`): real model, real clip.
  `frame-gen-pacing` asserts 0 output drops / 0 vo-delayed / 0 mistimed at each ratio;
  `frame-gen-hdr` runs the same on PQ content and asserts no tone-map regression;
  `frame-gen-governor` forces a budget squeeze and asserts the ladder de-escalates without
  a single missed vsync.
- **Regression coverage that would have failed before the fix** is required per project
  rule; the `pre_tex` pool in particular gets a case that renders two PRE frames in one
  flip and asserts neither falls back to the full pipeline.
- Benchmarks stay manual and user-run, per project rule.

Because this touches the sync/timing, renderer and swapchain paths, the gate is the
**full hardware functional acceptance** plus `meson test -C build -t 2`, not the WARP
matrix.

## Diagnostics

New `--perfprofiling` columns: `fg_us` (GPU time), `fg_ratio`, `fg_k`, `fg_synth`,
`fg_repeat`, `fg_passthrough`, `fg_cut`, `fg_fallback`, `fg_tier`. Rate-limited verbose
lines on every governor transition, backend selection, model load, and auto-disable, so a
field log explains any smoothness change without a repro.

## Phases

| # | Deliverable | Gate |
| --- | --- | --- |
| 0 | `TOOLS/fg-convert-model.py`, weights wrap, CPU reference implementation, offline quality baseline vs ground truth | unit tests |
| 1 | **DONE** - libplacebo `pre_tex` pool + `pl_frame_synth` hook + mixer bypass; mpv `--frame-gen=blend`, `--frame-gen-threshold`, per-vsync phase wiring | WARP matrix |
| 2 | `video/out/d3d12/fg/`: D3D12 objects, embedded DXIL, op set, weight upload | unit tests vs CPU reference |
| 3 | RIFE graph + pacing (display-locked phase, k-repeat, ratio cap, passthrough, scene cut) | WARP matrix |
| 4 | Governor, quality tiers, arch-specialized variants | hardware acceptance |
| 5 | Acceptance cases, perfprofiling columns, `DOCS/`, wiki, defaults decision | full hardware gate |
| 6 | LinAlg Matrix backend behind probe; duplicate-frame/telecine handling (`--frame-gen-dedup`) | hardware acceptance |

Phase 1 is deliberately ML-free so the invasive libplacebo change is validated on its own.

## Rejected alternatives

- **Synthesize at integer 2x/3x/4x of video fps, then tscale onto the vsync grid.** This
  is what SVP-style setups do and it reintroduces exactly the artifacts the user wants
  gone: 24->96 on 144 Hz needs 1.5 vsyncs per frame, so tscale blends again. Display-locked
  synthesis with k-repeat gives the same or better smoothness with no blending at all.
- **FG in mpv on the mapped `pl_frame` planes, before libplacebo.** Needs no libplacebo
  change, but real frames would be debanded in YUV and synthetic ones in RGB - a
  subtle gradient difference alternating at video rate. Also re-implements chroma
  upscaling worse than libplacebo already does it.
- **FG after the full render, at display resolution.** Simplest and format-proof, but
  costs 4x more on the common 1080p-on-4K case and interpolates baked-in subtitles.
- **Out-of-process (VapourSynth / vs-mlrt).** CPU threads, IPC, extra copies - fails the
  no-CPU-block requirement outright.

## Implementation notes (phase 1)

- The synthesis timestep needs mpv's vsync-relative PTS, which was gated on
  `--interpolation`. `draw_frame` now enables it for either consumer
  (`want_temporal`), otherwise `pl_queue` reports every frame at timestamp 0 and
  synthesis degenerates to permanent passthrough.
- With `frame_mixer == NULL` the mix radius is 0, which sends `pl_queue` down its
  `oversample()` path. That is exactly right: it returns "the previous frame and the
  following frame", which is the bracketing pair synthesis needs. No radius override
  is necessary - but `vo_set_queue_params` still has to request >= 3 frames so the
  queue actually holds a future frame.
- **Latent NULL deref uncovered, now fixed.** `pl_render_image_prepare`'s PRE-reuse
  check dereferenced `refp->texture->params.w`. On the zero-copy d3d12va path plane
  textures only exist after `frame->acquire`, which has not run at that point. The old
  single-`pre_owner` design made the branch unreachable for unacquired frames; with the
  pool (and a composite surviving from the mix call) it became reachable and crashed
  immediately - ACCESS_VIOLATION in `pl_render_image_prepare`, ~1.4 s into playback.
  The geometry cross-check is now skipped when the plane texture is not mapped, which
  is safe because signatures are never reused across a format change.
- The synthesized frame is deliberately *not* a member of `rr->frames`: it has no
  source signature, must not take part in eviction, and its composite lives in a
  dedicated `synth_tex` outside the pool (`cached_frame.pre_external`).
- A plain redraw (OSD change) reuses the synthesized frame via `synth_key`, so an OSD
  update never re-runs the synthesizer.
- `gl_FragCoord` indexing is correct and this is settled, not assumed: `dispatch.c`
  defines `frag_pos(id) = vec2(id) + 0.5` and
  `gl_FragCoord = vec4(frag_pos(gl_GlobalInvocationID), 0, 1)`, so
  `ivec2(gl_FragCoord.xy)` is the destination texel index under an identity mapping in
  both the fragment and compute paths - the compute macro exists precisely to match the
  fragment convention.

## Acceptance coverage and its gap

`frame_gen_cases()` adds `frame-gen-blend`, `frame-gen-disables-interpolation` and
`frame-gen-ratio-cap-off` (all WARP-capable) plus `frame-gen-prepare-zero-copy`
(hardware only). `check_frame_gen_active` fails the run if zero frames were synthesized,
which is the silent-passthrough failure mode.

`frame-gen-prepare-zero-copy` runs on its own light fixture rather than the supplied
sample. `ensure_hwdec_sample()` encodes 640x360 @ 120 fps for 10 s with the mpv binary
under test (libx265, falling back to `h264_mf`), streaming the raw frames through stdin
so nothing multi-hundred-MB is staged on disk, and the case is skipped with a reason if
no encoder is available. This matters because the harness's own synthetic input is a raw
y4m: software-decoded frames always have mapped plane textures, so they never exercise
the zero-copy path at all, and the heavyweight gate samples drop frames so the prepare
pipeline never stays populated.

**Residual gap, measured not assumed.** The unmapped-plane state itself is *not*
asserted, because it is genuinely rare: the renderer's "planes not mapped" trace fires
**twice in 12 s** on 4K120 content and **zero** times on the 8K gate sample or on the
light fixture. A `required` pattern on it would be flaky, which is worse than an honest
gap - a flaky assertion gets disabled and then covers nothing. The guard is justified by
the crash reproduction and by the invariant (a zero-copy frame has no plane textures
before `acquire`), not by a regression test.

If this needs closing later, the honest route is a deterministic unit-level exercise of
`pl_render_image_prepare`'s reuse check, not more fixture tuning - three different
fixtures were tried and none makes the state reliable.

## Open questions

- Actual fp16-SIMT throughput of the conv kernels on Blackwell - the whole ratio/tier
  table depends on it. **Phase 1 measurement, everything else is estimate.**
- Whether PQ-encoded HDR input degrades RIFE quality enough to need per-transfer
  normalization tuning or a separate model variant.
- Whether the inbox `DirectML.dll` version on Windows 11 25H2 exposes enough of the op set
  to be a fair comparison backend, and how large the tensor-core gap actually is.
- Whether `--frame-gen` should ever become a shipped default. Deferred to phase 5.

## Last verified

2026-08-06 against `subprojects/libplacebo/src/renderer.c` (`render_frame_cached`,
`pass_read_image`, `pass_scale_main`, `pass_convert_colors`, `draw_overlays`),
`subprojects/libplacebo/src/d3d12/gpu_pass.c`, `subprojects/libplacebo/src/include/libplacebo/d3d12.h`,
`video/out/vo.c` (`ideal_frame_vsync`), `video/out/vo_gpu_next.c` (`pts_offset`,
`vo_set_queue_params`). API status researched 2026-08-06 from the DirectX developer blog
and the Microsoft DirectML repository.
