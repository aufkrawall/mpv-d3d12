# ML frame generation

**Status (2026-08-09): RIFE playback, reduced-resolution inference, texture tail,
governor, diagnostics, and acceptance are implemented.** `--frame-gen=rife` loads an
external RIFE 4.25 fp32 `.fgm`, runs the learned graph entirely on libplacebo's GPU
dispatch, and finishes with a full-source-resolution hardware-filtered texture warp.
The shipped default remains `--frame-gen=no`; `blend` remains the plumbing/A-B
reference. Scene-cut selection, additional model tiers, fp16/int8, and LinAlg Matrix
are future work, not implicit claims of this implementation.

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

## Backend decision and current implementation

The implementation deliberately proves the graph and playback contract on libplacebo's
existing cross-vendor compute path first. `video/out/fg/` emits generated GLSL through
`pl_shader_custom` and `pl_dispatch_compute`. On D3D12, libplacebo compiles that GLSL to
SPIR-V, translates it to HLSL 5.1, compiles DXBC with `D3DCompile`, and caches the result.
Weights, activations, and accumulation are fp32. There is no hand-written DXIL, fp16,
int8, DirectML, or matrix-intrinsic backend in the current tree.

That choice has useful properties: it works on every libplacebo compute backend, adds no
runtime DLL, stays on the renderer's existing queue, and made numerical validation of all
158 model tensors possible before introducing another compiler/runtime. It is not a claim
that fp32 SM5.1 is the final performance ceiling.

The alternatives researched on 2026-08-06 remain future/rejected work:

| Candidate | Status | Reason |
| --- | --- | --- |
| LinAlg Matrix (SM6.10) | Future experiment | Promising matrix path, but preview/driver coverage and Agility redistribution must be re-evaluated before it can be a portable default. |
| DirectML | Rejected as primary | Maintenance-mode API and a second graph/runtime contract for a load-bearing feature. No backend was implemented. |
| Windows ML / ONNX Runtime | Rejected | Adds CPU-side scheduling/session behavior that conflicts with the render-path constraint. |
| Vendor frame-generation SDKs | Rejected | Not cross-vendor and generally require game-engine motion/depth inputs unavailable for decoded video. |

An alternate backend should preserve `fg_net`'s tensor/operation contract and the
libplacebo synthesis API so pacing, fallback, and diagnostics do not change with it.

## Pipeline placement

Insert between the fork's existing `PL_PREPARE_PRE` and `PL_PREPARE_POST` phases
(`subprojects/libplacebo/src/renderer.c:4083` `render_frame_cached`).

```
decode -> map -> [PRE: pass_read_image]  -> pre_tex (source res, normalized RGB,
                                                     source TRC, premul alpha)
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

`pass_read_image()` has already merged planes and run
`pl_shader_decode_color_ex()`. PRE is therefore normalized full-range RGB in the
source transfer function, with alpha premultiplied when present; the earlier claim
that it was usually YUV was wrong. The texture bridge makes normalization and alpha
handling explicit, samples directly onto the padded inference grid, and re-encodes
the representation after the full-resolution merge. PQ/HLG remain transfer-encoded
and bounded rather than being linearized or tone mapped at this stage.

Only the PRE-stage hook exists. There is no POST-stage option: it would make work scale
with display resolution and can interpolate overlays, so it is not an equivalent path.

### Required libplacebo change

`rr->pre_tex` is deliberately a **single shared texture** - the comment at
`renderer.c:4109` states that a cached frame's PRE result is only valid while it owns it,
and anything else falls back to the full pipeline. FG needs at least two live
simultaneously (t0, t1) plus the synthesized one. `pre_tex` becomes a small
signature-keyed pool (size = lookahead + 2), with the same invalidation rules on geometry
or format change. This is the one unavoidable structural change to the renderer.

New public surface in libplacebo (abridged):

```c
struct pl_frame_synth {
    bool (*synth)(void *priv, const struct pl_synth_params *params);
    void (*info)(void *priv, const struct pl_synth_info *info);
    void *priv;
    uint64_t signature;
    float threshold, max_ratio;
    uint64_t vsync_index;
};
// in struct pl_render_params: const struct pl_frame_synth *frame_synth;
```

`pl_synth_params` carries both endpoint textures and metadata, normalized phase, output,
source/display ratio, and repeat count. Returning false safely selects a real frame. The
optional `info` callback reports synthesized, repeated, passthrough, or fallback on every
vsync. `signature` invalidates only synthesized-image reuse when the model, flow settings,
or governor tier changes; this prevents a live option change from presenting an image
generated under stale settings. When `frame_synth` is set, `frame_mixer` is ignored.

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

All inference and texture work is submitted through libplacebo's ordinary dispatch API,
so endpoint PRE passes, RIFE, POST, and presentation retain backend-native ordering on the
same GPU queue. There is no explicit D3D12 hold/release bridge and no second command-list
or descriptor-heap implementation in mpv.

The model weights are uploaded once to a persistent `pl_buf`. Activation tensors are
fp32 `r32f` texel buffers that grow lazily for a new shape and are then reused. The two
endpoint textures are sampled directly onto the padded inference grid; after the graph
produces flow and mask, the final backward warp and merge sample the endpoint textures
with hardware bilinear filtering and write a full-source-resolution output texture.

Playback performs no tensor readback and never waits for timing. One reusable `pl_timer`
is assigned to each dispatch position because a single timer retains only 16 results. A
completed synthesized frame is recognized through its last timer, then all dispatch
results for that frame are aggregated; an unfinished set is left queued for a later
vsync. Blocking readbacks exist only in explicit validation/benchmark developer modes.

## Tensor-op layer

There is one backend today, implemented in `video/out/fg/` on libplacebo compute:

- fp32 NHWC tensors in `r32f` texel buffers, channel-fastest;
- one persistent weight buffer, including a one-time parity regrouping of transposed-
  convolution weights;
- implicit-GEMM `conv2d` with fused LeakyReLU/ResConv residual; the staged im2col patch
  is stored four adjacent output pixels per vec4 so the inner loop does 128-bit shared
  loads and vector accumulates, while global staging reads stay scalar and kk-fastest;
  the tile shape (block size + register micro-tile) comes from a small deterministic
  per-layer search over the thread-decomposition invariant, the device shared-memory
  limit, a bn<=cout waste cap, arithmetic intensity, a workgroup-count floor, and
  live-output coverage (`conv.c:pick_tile`);
- stride-2 4x4 transposed convolution decomposed into four 2x2 parity convolutions;
- bilinear resize, backward warp, channel copy/fill, add, sigmoid-mask merge;
- dispatch dimensions carried as shader parameters so resizing does not create a new
  shader source merely because tensor lengths changed;
- self-tests at runtime for convolution, transposed convolution, resize, warp, and
  elementwise operations before the model is allowed to run.

The buffer graph remains available to compare against numpy fixtures. Playback uses its
inference-only result (flow and mask) and performs the final full-resolution warp/merge on
textures. A LinAlg or other accelerated backend is open work; no DirectML backend or
`--frame-gen-backend` option exists.

## Model

The supported architecture is RIFE 4.25 IFNet with an arbitrary timestep input. The
runtime requires all 158 expected tensors and currently executes only fp32 weights.
`TOOLS/fg-convert-model.py` converts an already-downloaded safetensors file to the compact
`.fgm` container. mpv does not embed or download weights; the user supplies the blob with
`--frame-gen-model=<path>`. Missing, malformed, fp16-only, or incomplete models produce an
explicit error and safe real-frame fallback, never a silent switch to `blend`.

Acceptance does not need network access or copyrighted model distribution: it generates
a structurally complete, deterministic zero-weight fp32 model locally. That fixture still
loads all 158 tensors and executes every graph dispatch, while producing zero flow and a
0.5 mask (therefore a 50/50 texture merge). A real converted RIFE 4.25 model has passed
the buffer and texture numerical validators; visual-quality claims still require human
inspection on real SDR/HDR content.

## Quality tiers and the budget governor

There is one model and one precision tier. The explicit quality controls are
`--frame-gen-flow-scale` and `--frame-gen-flow-div=1|2|4`. `flow-div` runs the complete
flow/mask graph at 1/div resolution, then applies the result to endpoint textures at full
source resolution. This reduces motion-estimation work, not output resolution or storage
precision.

The default-on governor consumes only completed aggregate GPU timer samples, maintains an
EMA, and compares it with `--frame-gen-budget` times the display period multiplied by the
current whole-vsync repeat. Decisions occur only when the source-frame signature changes.
After sustained overload it:

1. increases cadence repeat `k`, at most two steps beyond the user's ratio-cap cadence;
2. raises `flow-div` from 1 to 2 to 4;
3. disables learned synthesis and presents real frames;
4. periodically probes after 120 source boundaries, then recovers div and cadence after
   sustained headroom.

It uses separate overload/headroom thresholds, streaks, and a cooldown to avoid
oscillation. A material source/display-ratio change resets emergency degradation to the
user settings so a new file or refresh mode cannot remain stuck at an old tier. Every
transition changes the synthesis configuration signature, invalidating cached generated
frames without flushing ordinary renderer caches.

## Failure modes and fallbacks

| Condition | Behavior |
| --- | --- |
| Scene cut | No dedicated detector exists yet. The learned graph runs normally; explicit cut selection remains future work. |
| Seek / queue reset | Renderer endpoint/synthesis caches are invalidated; real frames are presented until a valid bracketing pair exists. |
| Pause / `still` / redraw | FG off (matches existing `frame_mixer = NULL` on pause). |
| Last frame / EOF | No t1, present real. |
| Format, crop, rotation, or resolution mismatch | libplacebo declines synthesis and runs its ordinary real-frame path; tensors are recreated lazily for the next valid shape. |
| Model/resource/shader/dispatch failure | Callback returns false and libplacebo selects a real frame. `rife` never silently substitutes `blend`. |
| Live model/flow/governor change | Runtime/config signature changes, so stale synthesized cache entries cannot be reused. |
| No useful display/source interval | Threshold/ratio logic naturally chooses real frames. |

## Options

All are gpu-next options. The shipped default remains off:

```
--frame-gen=no|blend|rife               (default no)
--frame-gen-threshold=<0..0.5>          (default 0.01)
--frame-gen-max-ratio=<1..8>            (default 3)
--frame-gen-model=<path>                (required for rife)
--frame-gen-flow-scale=<0.125..1>       (default 1)
--frame-gen-flow-div=1|2|4              (default 1)
--frame-gen-governor=yes|no             (default yes)
--frame-gen-budget=<0.1..0.9>           (default 0.5)
--frame-gen-validate=<fixture>           (developer validation)
--frame-gen-benchmark=<WxH[:S][/D],...> (manual developer profiling only)
```

When frame generation is active, mpv logs that it is disabling `--interpolation` and owns
the temporal path. The shipped-defaults manifest is unchanged, so existing users see no
behavior change until they opt in. The complete option semantics live in
`DOCS/man/options.rst`.

## Performance model

Frame budget is 6.94 ms at 144 Hz and 4.17 ms at 240 Hz. The governor's learned-work
allowance is `display_period * frame-gen-budget * repeat`: with the default 0.5 at
144 Hz that is 3.47 ms for `k=1` and 6.94 ms for `k=2`. POST/output work is separate and
is paid once for each unique synthesized image, so cadence repeat reduces both graph and
renderer work.

This fp32 compute implementation is a correctness baseline with an emergency quality
ladder, not a claim that 4K learned interpolation meets the final target. Manual profiling
of real content and visual comparison of div 1/2/4 are still required before recommending
a default. In particular, do not extrapolate tensor-core or fp16 throughput from this
backend; neither path exists yet.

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

The later buffer-graph work measured 108 ms for a 4K, scale-0.5, div-1 forward pass on
the same machine before the texture playback bridge. That historical result motivated
running the full inference graph at reduced resolution and keeping only the final
hardware-filtered warp/merge at full resolution; it is not a current playback benchmark.

A 2026-08-09 native-hardware smoke at 320x192, div 4, with the complete zero-weight
158-tensor graph produced 95 retired aggregate timing samples at roughly 7.1 ms average
and 8.0 ms p95. This verifies non-blocking timing and full dispatch coverage, not scaling
or visual quality. No new manual benchmark was run as part of the acceptance work.

Do not measure added GPU work at native 4K120: the same clip is already saturated
without any new feature (35 output drops in 10 s), so differences are not attributable.

## Kernel A/B (2026-08-10, RTX 5070)

Correction 2026-08-23: this dev machine's GPU is an **RTX 5070** (`nvidia-smi`),
not the 5090 earlier entries assumed — every number in this file measured
"on the 5090" is a 5070-class number, i.e. realistic target-card data.

The convolution inner kernel was vectorized (vec4-packed staging, register micro-tiles,
per-layer tile search; commit `0e33238570`). Interleaved A/B against the previous kernel
under the same GPU conditions, best-of-5 `--frame-gen-benchmark`:

| Config | previous | vec4+search |
| --- | --- | --- |
| 4K scale 0.5, div 1 | 104.4 / 104.9 ms | **98.4 / 94.6 ms** (~6-10%) |
| 4K scale 0.5, div 4 | 20.1 ms | **18.6 ms** (~7%) |
| 512x512 scale 1.0, div 1 | 16.8 ms | ~equal (noise) |

The div-1 win concentrates exactly where predicted: the full-resolution head encoder
(`conv2d 1920x1088 16->16` 23.8->17.2 ms; its `16->4` transposed convolution went
28.9 -> 13.9 ms across the whole effort). Cross-process absolute numbers drift several
percent with GPU clock state - only interleaved comparisons are trustworthy.

Two traps this landed, both now guarded or documented in `conv.c`: a tile whose
`MT * NT != CONV_THREADS` decomposes 64 threads into more lm values than the micro-tile
has rows and silently stores overlapping garbage (the self-test missed it because NT=1
tiers make stray threads store-guarded); and fxc refuses shaders that dynamically index
local vectors (`v[q]`, `acc[i][j][q]`) with X3511 - component access must be unrolled.
Profiler labels now carry the chosen tile `[tBMxBN rRMxRN]`.

The root-level `fx512*.bin` validation fixtures are no longer tracked; regenerate them
with `TOOLS/fg-reference.py --dump-fixture ... --flow-div {1,2,4}` (they must be
FGFIX002 v2 format with the flow-div header).

## Testing

- **Unit (`meson test`)**: model-container parsing and governor cadence/overload/recovery/
  ratio-reset behavior. GPU op self-tests run when `fg_ops_create` initializes.
- **Numerical fixtures**: `--frame-gen-validate` compares the buffer graph and the complete
  texture bridge with the independent numpy reference at div 1, 2, and 4 (tolerance
  1e-3). This is the guard against plausible-looking but numerically wrong inference.
- **WARP acceptance**: `frame-gen-blend`, `frame-gen-disables-interpolation`,
  `frame-gen-ratio-cap-off`, and `frame-gen-rife-missing-model`. The last case verifies
  explicit safe fallback and that learned mode never silently becomes `blend`.
- **Native-hardware acceptance**: `frame-gen-prepare-zero-copy` exercises the two-slot PRE
  pool on a decoder-backed sample. `frame-gen-rife` generates a 320x192 24 fps hwdec
  fixture and executes the complete 158-tensor graph at div 4; it requires model load,
  texture-runtime initialization, and nonzero synthesized activity. The fixture is
  320x192 because NVIDIA D3D12VA rejects the earlier 160x96 extent before rendering.
- **Self-contained CI model**: when no real `rife425.fgm` is present, hardware/full mode
  creates a structurally complete zero-weight fp32 `.fgm` locally with no numpy or
  network dependency.
- Benchmarks stay manual and user-run, per project rule.

Because this touches the sync/timing, renderer and swapchain paths, the gate is the
**full hardware functional acceptance** plus `meson test -C build -t 2`, not the WARP
matrix.

## Diagnostics

New `--perfprofiling` columns: `fg_us` (GPU time), `fg_ratio`, `fg_k`, `fg_synth`,
`fg_repeat`, `fg_passthrough`, `fg_cut`, `fg_fallback`, `fg_tier`. `fg_us=-1` means no
complete delayed timer set retired on that vsync. Tiers are 0=off/unclassified, 1=blend,
2=RIFE div1, 3=RIFE div2, 4=RIFE div4. `fg_cut` is reserved and remains zero until scene
cut selection exists. Session summaries include all outcome counters plus an `fg_gpu`
aggregate. Verbose lines identify model/runtime creation and every governor transition.

## Phases

| # | Deliverable | Gate |
| --- | --- | --- |
| 0 | **Done:** converter, model parser, numpy reference, binary fixtures | model tests + validation |
| 1 | **Done:** libplacebo PRE pool/synth hook, mixer bypass, display-grid blend path | WARP + hardware prepare cases |
| 2 | **Done:** fp32 libplacebo compute op set, weight upload, RIFE 4.25 graph | runtime self-tests + div 1/2/4 fixtures |
| 3 | **Done except scene cuts:** texture input/tail, `rife` playback, phase, repeats, ratio cap, passthrough | native learned-path acceptance |
| 4 | **Partial:** EMA governor and div/cadence tiers done; alternate model/precision/backend tiers remain future | governor unit + hardware smoke |
| 5 | **Done:** self-contained acceptance, complete per-vsync perfprofiling, manpage/wiki, default remains off | full hardware gate + `meson test` |
| 6 | **Future:** scene-cut selection, visual-quality decisions, accelerated backend, duplicate/telecine policy | quality corpus + hardware gates |

## Rejected alternatives

- **Synthesize at integer 2x/3x/4x of video fps, then tscale onto the vsync grid.** This
  is what SVP-style setups do and it reintroduces exactly the artifacts the user wants
  gone: 24->96 on 144 Hz needs 1.5 vsyncs per frame, so tscale blends again. Display-locked
  synthesis with k-repeat gives the same or better smoothness with no blending at all.
- **FG in mpv on the mapped `pl_frame` planes, before libplacebo.** Needs no libplacebo
  change, but must independently decode YUV/range/chroma/alpha and would bypass the exact
  deband/chroma/color-decode provenance used by real frames. The PRE composite is already
  normalized RGB, which is the shared seam this implementation uses.
- **FG after the full render, at display resolution.** Simplest and format-proof, but
  costs 4x more on the common 1080p-on-4K case and interpolates baked-in subtitles.
- **Out-of-process (VapourSynth / vs-mlrt).** CPU threads, IPC, extra copies - fails the
  no-CPU-block requirement outright.

## Renderer and pacing implementation notes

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

## Acceptance details and remaining gaps

`frame_gen_cases()` covers the blend path, interpolation takeover, ratio-cap fallback,
missing-model fallback, native zero-copy PRE preparation, and the full learned graph.
`check_frame_gen_active` fails if zero frames were synthesized, which catches the dangerous
case where bad phase plumbing makes normal-looking playback silently pass every real frame.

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

The learned case deliberately verifies execution and renderer safety rather than visual
quality: zero weights make it deterministic and distributable, but cannot expose motion
artifacts. There is also no automated scene-cut case because the feature has no cut
detector yet. Both are explicit remaining gates, not implied coverage.

## Open questions

- Visible quality of `flow-div=2` and `4` on real 4K motion, and whether either is a
  defensible automatic tier.
- Whether PQ-encoded HDR input degrades RIFE quality enough to need per-transfer
  normalization or a separately trained model.
- A non-blocking scene-cut detector and GPU-side real/synth selection policy.
- Whether model weights should remain explicitly external or gain an opt-in, hashed
  packaging flow. Runtime downloading remains out of scope.
- Whether a retail LinAlg/other matrix backend can materially close the performance gap
  without sacrificing cross-vendor fallback or the single-queue contract.
- Performance on the target resolution/refresh corpus under a user-authorized manual
  benchmark, and whether `--frame-gen` should ever become a shipped default.

## Last verified

2026-08-10 against `video/out/fg/` (vec4 kernel + tile search), `video/out/vo_gpu_next.c`,
perfprofiling, `TOOLS/d3d12-acceptance.py`, and both copies of libplacebo's
`renderer.h`/`renderer.c`. Full hardware acceptance passed 55/55 on the same tree
(including native-D3D12VA `frame-gen-rife`); unit tests 266/266.
