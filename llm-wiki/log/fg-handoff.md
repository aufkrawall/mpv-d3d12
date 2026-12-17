# Frame generation — hand-off

Updated 2026-08-09 (previous revision 2026-08-08). Standalone: the implemented
state, validation contract, remaining quality work, and traps needed to resume
in a fresh session. `llm-wiki/frame-generation.md` holds the longer rationale.

**One-line state:** the ordered work in the previous hand-off is implemented.
`--frame-gen=rife` loads an external fp32 RIFE 4.25 `.fgm`, runs the learned
graph through libplacebo compute at flow div 1/2/4, and performs the final warp
and mask merge on full-resolution textures. Display-grid pacing, ratio repeats,
safe real-frame fallback, an EMA budget governor, complete per-vsync profiling,
and self-contained native-hardware acceptance are wired. The default remains
`--frame-gen=no`.

**What is deliberately not claimed:** no scene-cut detector, alternate model,
fp16/int8/matrix backend, embedded/downloaded weights, or visual-quality verdict
exists yet. No new manual benchmark was run. §3 and §5 retain the historical
performance analysis; §6 records what actually landed and §11 lists future work.

---

## 1. Start here

```powershell
# Every build/test command must run through this. See section 4.
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "ninja -C build mpv.exe mpv.com"
```

```powershell
# Time and profile the forward pass at a real resolution
build\mpv.com --no-config --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 `
  --hwdec=d3d12va --frame-gen=rife --frame-gen-model=rife425.fgm `
  --frame-gen-benchmark=3840x2160:0.5 --length=1 --ao=null --msg-level=all=info `
  "H:\forti\<capture>.mkv"
```

---

## 2. Completion update

The two mechanical build errors described by the previous revision were fixed.
Fixture loading is centralized in `video/out/fg/fixture.c`, understands v2
`flow_div`, and validates bounds before exposing tensor data. The buffer graph
and full texture bridge pass the independent reference at div 1, 2, and 4; the
largest texture comparison error observed was about `5e-5` against a `1e-3`
tolerance.

The tree builds through `TOOLS/dev-shell.ps1`. Focused `fg-governor`, WARP
missing-model fallback, native D3D12VA learned-graph acceptance, and live
perfprofiling checks pass. The final full hardware matrix and full unit-test
results are recorded under Repo state and in `llm-wiki/log/recent.md`, rather
than duplicated in this historical status paragraph.

---

## 3. The retraction — read before optimising anything

The previous hand-off concluded, from a profile showing the convolution running
at **0.26 % of the GPU's fp32 peak** and ~258 G texel loads/s, that the kernel
was "load-issue bound", that even a perfect compute shader misses the budget,
and that the SM 6.10 `dx::linalg` tensor path was therefore *required*.

That inference was wrong. 0.26 % of peak is not a hardware ceiling, it is a bad
kernel. The old convolution indexed its input as `(sy*iw + sx)*ic + ci` with
adjacent lanes differing in `x`, so neighbouring lanes sat `4*ic` floats apart —
3 KB at `ic=192` — and every warp-wide load touched a **separate cache line per
lane**. 258 G lane-loads/s at one cache line each would be ~33 TB/s of traffic,
far past L2. The kernel was **memory-transaction bound on its access pattern**,
not at any hardware limit. A 5090 issues warp-wide loads about 200x faster than
that figure implies, which is the arithmetic that should have flagged it.

Recast as an implicit GEMM with shared-memory staging (`video/out/fg/conv.c`),
the same network on the same hardware went from 142 ms to 108 ms at 4K, with
individual layers improving up to **12.7x**. No API change, no tensor cores.

**Consequence: the three-way decision the previous hand-off called "the open
question that blocks everything else" is void.** Do not build the Agility-SDK
preview backend, do not cut to 1080p, and do not swap the model on the strength
of that measurement. §5 has the current gap and where it is.

The §10 research on Cooperative Vectors / LinAlg / DirectML / Windows ML is
still accurate and still worth not repeating — it just is not urgent.

---

## 4. Build environment — unchanged, still mandatory

`TOOLS/dev-shell.ps1` reproduces the environment `build-release.py` constructs.
**Use it for every ninja / meson / acceptance invocation.** A plain shell is
missing NASM, the python3 shim, the real `cargo.exe`, and the compiler
variables, and an incomplete PATH does not fail where the problem is — Meson
regeneration dies inside the aom CMake subproject with
`CMAKE_ASM_NASM_COMPILER "nasm" is not a full path`. Regeneration works;
`meson.build` may be edited; new source files can be added normally (this
session added four).

It prints `Der Befehl "vswhere.exe" ... nicht gefunden` on every run. That is
harmless — vcvarsall emits it and the environment still comes up correctly.

```powershell
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "ninja -C build mpv.exe mpv.com"
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "meson test -C build -t 2"

# WARP matrix (no media needed) - ordinary-change gate
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "python TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode warp --extended --timeout 180 --output build/d3d12-acceptance.json"

# Full hardware functional acceptance - the gate for anything touching
# sync/timing, renderer, swapchain or hwdec. Frame generation always touches
# these, so this is the gate for this work. Takes a while.
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "python TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode full --extended --no-benchmarks --timeout 300 --input av1=testvideo/8k60fpshdr.mp4 --output build/d3d12-acceptance.json"
```

Benchmarks are **manual and user-run**. Never `--mode full` without
`--no-benchmarks`, never `--benchmark-only`.

### Test media

- `H:\forti\<capture_*.mkv>` — **3840x2160 yuv420p10, bt.709 SDR, 120 fps AV1**,
  the user's real content and the clip they asked to test with (4K60 SDR +
  `--hwdec=d3d12va`; use `--speed=0.5` for an effective 4K60). **The filename
  rotates** — enumerate the directory, do not hardcode. Sizes range from 30 MB
  to 28 GB; pick a small one for init-only runs.
- `testvideo/8k60fpshdr.mp4` — the documented `--input av1=` gate fixture.
- Never measure added GPU work at native 4K120: that clip is already saturated
  without any new feature.
- `ffprobe` is **not** at the path CLAUDE.md lists. Use
  `build/mpv.com --vo=null --frames=1 -v <clip>` and read the `[vd]` lines.

---

## 5. The budget, and where the remaining gap is

**Target: 4K60 usable on an RTX 5070 with other shader load active.** Against a
120 Hz budget (8.33 ms, 80 % rule → 6.7 ms) with EWA scaling and tone mapping
already consuming part of it, the network's own budget at 4K is **2–3 ms**. All
measurements below are on the development machine, whose GPU is confirmed
**RTX 5070** (2026-08-23 correction; an earlier revision said 5090) — so the
target card and the measurement card are the same, and the numbers below are
not upper bounds.

### Measured, 4K (3840x2160, padded 3840x2176), scale 0.5, best of 5

| | total |
| --- | --- |
| previous hand-off's extrapolation from 512² | ~550 ms |
| actually measured at the start of this session | **142.1 ms** |
| after the convolution rewrite | (same run) |
| after the transposed-convolution rewrite | **108.5 ms** |

### 512x512 forward pass (the validation fixtures)

| | scale 1.0 | scale 0.5 |
| --- | --- | --- |
| before | 36.7 ms | 22.4 ms |
| after GEMM convolution | 20.1 ms | 13.7 ms |
| after transposed-convolution rewrite | 18.9 ms | 16.1 ms |

Note the scale-0.5 regression at 512². It is real and it is the same cause as
the `cnn3` regression below: four small dispatches under-occupy the GPU where
one large one did not. It does not appear at 4K.

### Where the 108 ms goes (4K, scale 0.5, `--frame-gen-benchmark`)

| Dispatch | Total | Calls |
| --- | --- | --- |
| `conv_transpose2d 1920x1088 16->4` (head cnn3) | **27.8 ms** | 8 |
| `conv2d 1920x1088 16->16` (head cnn1/cnn2) | **19.4 ms** | 4 |
| `warp 3840x2176x4` | 5.0 ms | 8 |
| `conv2d 240x136 64->64` | 5.0 ms | 8 |
| `conv2d 480x272 32->32` | 4.9 ms | 8 |
| `warp 3840x2176x3` | 4.8 ms | 10 |
| `conv2d 120x68 96->96` | 4.1 ms | 8 |
| `conv2d 60x34 128->128` | 3.7 ms | 8 |
| `resize into 3840x2176x8` | 3.6 ms | 5 |
| `add 3840x2176x4` | 2.6 ms | 4 |
| `conv2d 30x17 192->192` | 2.5 ms | 8 |
| `conv_transpose2d 480x272 32->52` (block4 lastconv) | 2.2 ms | 4 |

Two things this says, and neither is visible at 512²:

- **The head encoder is 45 % of the pass** (cnn3 27.8 + cnn1/cnn2 19.4 + cnn0
  2.3). It runs at full resolution regardless of `--scale`, and its 4-channel
  output is immediately downsampled by every block that consumes it.
- **Full-resolution elementwise work is another ~17 %** (warps, resizes, adds).

Together, **62 % of the pass is full-resolution work** that a working-resolution
divisor removes. That is why §6 step 1 comes first.

### The projection — and why it still does not close

At `div=4` the pyramid and head run at 960x544, so everything above scales by
1/16, but a new full-resolution tail appears (downsample the pair in; upsample
flow and mask; two full-res warps; merge).

| | 5090 | 5070 (≈29 %) |
| --- | --- | --- |
| pyramid + head at div 4 | ~6.8 ms | ~23 ms |
| new full-resolution tail | ~2.3 ms | ~8 ms |
| **total** | **~9 ms** | **~31 ms** |
| budget | 0.6–0.9 ms | 2–3 ms |

**So `div` alone leaves ~10x.** Two further levers, both real:

> **2026-08-10 amendment:** lever 1 partially landed. The inner kernel is now
> vec4-packed with a per-layer tile search (`37ddc63138`); interleaved A/B measured
> 4K scale-0.5 div-1 104.9 -> 94.6 ms and div-4 20.1 -> 18.6 ms end-to-end on a 5090.
> The §3 projection above is historical: the div numbers there predate the vectorized
> kernel. The remaining gap to the 2–3 ms budget is unchanged in kind — re-profile
> before further kernel work; per-dispatch labels now include the chosen tile.

1. **The convolutions are still at roughly 1–3 % of fp32 peak.** The best of
   them (`conv2d 480x272 32->32`, 151 MMAC in 0.61 ms) is 2.5 %. A competent
   shared-memory GEMM reaches 15–30 %. Untried and cheap: `vec4` shared-memory
   reads (the tile is already laid out for it — declare `fg_as`/`fg_bs` as
   `vec4[BK][BM/4]` so one 128-bit load replaces four scalar ones), and larger
   register micro-tiles (`RM=RN=8`, which quadruples MACs per shared load).
2. **The full-resolution tail is ~9x off its own bandwidth floor.** It moves
   ~460 MB per synthesized frame, which is 0.26 ms at the 5090's 1.8 TB/s, not
   2.3 ms. The cause is the storage format: r32f texel buffers hold **one float
   per texel**, so a bilinear warp of a 3-channel image is 12 scattered scalar
   loads per output pixel, all done in arithmetic. Doing that stage as an
   ordinary libplacebo pass on an RGBA **texture** with hardware bilinear
   sampling should recover most of it — **and that is the same bridge the
   playback integration needs anyway** (§6 step 3). Do these together.

If both land, ~9 ms → plausibly ~1.5–2 ms on the 5090. That is the first
projection in this project that touches the budget. It is still a projection.

---

## 6. Ordered work — completion record

### Step 0 — complete: build and reference validation

The tree builds. Shared fixture loading replaced duplicated parsing, v2 fixtures
work, and the buffer graph plus texture bridge validate within `1e-3` at div 1,
2, and 4. The full repository unit suite remains the final post-build gate.

### Step 1 — complete: reduced-resolution inference

`fg_net_create(..., int div)` runs the entire pyramid **including the head** on
inputs downsampled by `div`, and does only the final backward warp and merge at
full resolution. The graph is split into `run_pyramid()` (inference resolution,
leaves flow in `*out_flow` and the mask in `net->mask`) and `fg_net_run()`,
which adds the full-resolution tail when `div > 1`.

Padding rule: the **inference** size is padded to the pyramid multiple and the
output size derived as `inference * div`, so the final upsample is exactly `div`
in both axes and the flow magnitude scaling is one factor. At `div == 1` this
reduces to the previous behaviour exactly, which is what keeps the existing
fixtures meaningful.

`TOOLS/fg/ifnet.py` takes a matching `flow_div=` and `fg-reference.py` a
`--flow-div`, so fixtures can be generated for the new path. **Validate at
`div=2` and `div=4`.**

One asymmetry, already handled with a warning rather than a silent mismatch:
the reference downsamples the real image and then pads the inference input,
while the C path pads the full-resolution input and then downsamples. Those
agree exactly only when no padding is needed, so generate fixtures at sizes that
divide evenly (512 with div 2 or 4 and scale 1.0 does: 512/4 = 128, a multiple
of the 64 pyramid multiple).

The graph split is implemented and validated. Playback consumes the
inference-only flow/mask result, avoiding the buffer-backed full-resolution tail.
Visual comparison of div 1/2/4 on real content remains required before changing
the default from div 1 or recommending an automatic quality policy.

### Step 2 — deferred correctly: re-profile before more convolution work

Step 1 changes which layers dominate. No manual benchmark was authorized or run,
so no speculative second kernel rewrite was made. Re-profile the reduced graph
before choosing further convolution work; the ranking has already changed twice.

`conv_transpose2d 1920x1088 16->4` deserves specific attention: it *regressed*
from 19.4 to 27.8 ms in the rewrite. With 4 output channels the shared-memory
staging is read four times before being discarded, so it cannot pay for itself,
and `pick_tile()` already degrades to a 128x4 tile using 17.2 KB of shared
memory — about 20 % occupancy. The honest fix is a no-staging variant for tiny
`cout` (which is what the old gather kernel effectively was). At `div=4` this
layer drops to ~1.7 ms, so decide with the step-1 profile in hand.

### Step 3 — complete: textures and playback bridge

`fg_synth_rife()` samples each PRE endpoint directly onto the padded inference
grid, runs the graph, and performs the final flow warp/mask merge on RGBA
textures with hardware bilinear filtering. `--frame-gen=rife` is live.

Correction to the previous hand-off: `pass_read_image()` has already decoded the
source representation. PRE is normalized full-range RGB in the source transfer
function, with premultiplied alpha when present — not usually YUV. PQ/HLG remain
transfer-encoded and bounded; no tone mapping or transfer linearization is done
inside frame generation.

### Step 4 — complete for the implemented tiers: governor

Whole-frame inference timing is aggregated non-blockingly with one `pl_timer`
per dispatch position. At source boundaries, the EMA governor compares it with
`display_period * budget * repeat`, then raises `k` (at most two emergency
steps), raises div 1→2→4, or disables synthesis. It periodically probes and
recovers div/cadence after sustained headroom. A material source/display ratio
change resets emergency degradation. There is no alternate model tier yet.

Note the project rule: reducing the *flow estimation* working scale is
legitimate; reducing output resolution or precision as a performance workaround
is not. `div` is the former — the output stays full resolution.

### Step 5 — implemented; final gate recorded separately

Acceptance covers blend, interpolation takeover, ratio fallback, explicit
missing-model fallback, zero-copy PRE preparation, and the full learned graph on
a generated native-D3D12VA fixture. A deterministic complete zero-weight model
makes learned-path CI self-contained. Perfprofiling exports `fg_us`, `fg_ratio`,
`fg_k`, `fg_synth`, `fg_repeat`, `fg_passthrough`, `fg_cut`, `fg_fallback`, and
`fg_tier`, plus summary counters. `fg_cut` is reserved/zero because scene-cut
selection is not implemented. Manpage, D3D12 docs, and wiki describe the actual
options. The defaults decision is unchanged: opt-in only.

---

## 7. How to validate — do this first, every time

```powershell
# Optional one-off for real-model validation. Playback never downloads weights.
curl -L -o rife425.safetensors `
  https://huggingface.co/mlx-community/RIFE-4.25/resolve/main/model.safetensors
python TOOLS/fg-convert-model.py rife425.safetensors -o rife425.fgm

# Fixtures use the v2 format with flow_div in the header.
python TOOLS/fg-reference.py --model rife425.fgm --dump-fixture fx512.bin `
  --size 512 --scale 1.0 -t 0.5
python TOOLS/fg-reference.py --model rife425.fgm --dump-fixture fx512s05.bin `
  --size 512 --scale 0.5 -t 0.5
python TOOLS/fg-reference.py --model rife425.fgm --dump-fixture fx512d2.bin `
  --size 512 --scale 1.0 -t 0.5 --flow-div 2
python TOOLS/fg-reference.py --model rife425.fgm --dump-fixture fx512d4.bin `
  --size 512 --scale 1.0 -t 0.5 --flow-div 4

# Run both the buffer and texture validators against one.
build\mpv.com --no-config --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 `
  --hwdec=d3d12va --frame-gen=rife --frame-gen-model=rife425.fgm `
  --frame-gen-validate=fx512.bin --length=2 --ao=null --msg-level=all=info <clip>
```

Last known-good: the buffer graph passes at div 1, 2, and 4, and the complete
texture bridge's largest observed max difference is about `5e-5`, tolerance
`1e-3`. **Any change to ops, graph, or texture bridge must keep this passing.**
It is the check that catches a forward pass that is wrong but plausible-looking.

`fg_ops_create` additionally self-tests every op against an independent
implementation and **refuses to start if it fails** — the transposed conv
against a *scatter*-form reference (the shader is a gather), the warp against an
exact integer shift including border clamp. It has caught six real bugs. Extend
it with every new op.

### Profiling

New this session and the thing that redirected the whole effort. `fg_prof_*`
(`video/out/fg/prof.c`) gives every profiled dispatch its own pooled `pl_timer`
and drains them together after the blocking readback, then prints a table
aggregated by label and sorted by GPU time. A `pl_timer` keeps only 16 result
slots and **silently drops the oldest**, which is why one shared timer cannot
measure a 159-dispatch pass.

It runs automatically on the third pass of `--frame-gen-validate` and on the
last iteration of `--frame-gen-benchmark`. The report lines are indented and do
**not** contain the string "frame generation" — `grep` for `"ms  "` too, or you
will see the header and conclude the table is empty.

---

## 8. Architecture as implemented — unchanged

### Where synthesis happens

```
decode -> map -> [PRE: pass_read_image]  -> pre_tex (source res, normalized RGB,
                                                     source TRC, premul alpha)
                          |
                          +-- mix_synth(): prev/next composites + phase -> synth_tex
                          |
                 [POST: pass_scale_main -> pass_convert_colors -> tone map -> overlays]
                          |
                 [mixer bypassed] -> pass_output_target (dither, present)
```

PRE output is source resolution, plane-merged, debanded, chroma-upscaled, and
representation-decoded to normalized full-range RGB in the source transfer,
with premultiplied alpha when present.
Consequences the whole design leans on: real and synthesized frames have
identical provenance, so no alternating-frame flicker; HDR arrives PQ/HLG-encoded
and therefore bounded 0–1, so **there is no HDR special case**; every pixel
format has already been normalized away; and it is upstream of `draw_overlays`,
so `--blend-subtitles=video` overlays are never interpolated.

### libplacebo (`subprojects/libplacebo/src/renderer.c`)

| Symbol | Role |
| --- | --- |
| `struct pre_slot`, `pre_pool[PRE_POOL_MAX]` | pool of pre-stage composites (cap 2 during synthesis) |
| `pre_pool_cap()` | 1 normally, 2 when `frame_synth` is set |
| `pre_find` / `pre_acquire` / `pre_orphan` / `pre_invalidate` | pool lifecycle |
| `rr->pre_pin` | signature `pre_acquire` may never evict |
| `mix_synth()` | the synthesis path; returns DONE / PASSTHROUGH / FAILED |
| `rr->synth`, `rr->synth_tex` | the synthesized frame, outside `rr->frames` |
| `cached_frame.pre_external` | "not pool-owned, trust it" |
| `rr->synth_key`, `rr->synth_group` | redraw reuse, vsync-group reuse |
| `rr->synth_config` | caller signature used to invalidate stale generated images after live option/tier changes |

Public API is `struct pl_frame_synth` in `src/include/libplacebo/renderer.h`,
referenced from `pl_render_params.frame_synth`. Its optional `info` callback
reports every synthesized/repeated/passthrough/fallback vsync; its `signature`
controls synthesized-cache validity. When set, `frame_mixer` is ignored.

**Every failure mode falls back to presenting a real frame.** No bracketing
pair, a vsync on a source frame, a declining callback, a failed allocation — all
return PASSTHROUGH or FAILED and the ordinary path runs. Synthesis can degrade
smoothness, never correctness. Keep this property.

### Pacing

Synthesis happens on the **display grid**: mpv's `frame->ideal_frame_vsync`
becomes `qparams.pts`, and that value *is* the interpolation phase.
`--interpolation` is force-disabled while frame generation is active.
`--frame-gen-max-ratio` holds one image for `k` whole vsyncs, anchored in
display time. Verified cadence: 144 / 72 / 48 unique images per second for
k = 1 / 2 / 3.

### The `video/out/fg/` module

Split this session; ops.c had reached 1440 lines.

| File | Contents |
| --- | --- |
| `conv.c` | both convolutions, sharing one implicit-GEMM kernel |
| `ops.c` | create/destroy, tensor allocation, fill/copy/resize/warp/add/merge |
| `selftest.c` | every op against an independent implementation |
| `internal.h` | dispatch grid, descriptor binding, the shared prelude |
| `prof.c` | per-dispatch GPU timing |
| `timing.c` | non-blocking whole-frame playback timing across every dispatch |
| `net.c` | the IFNet graph, validation, benchmark |
| `model.c` | weight blob parsing |
| `fixture.c` | bounds-checked shared v2 validation-fixture loading |
| `synth.c` | endpoint texture conversion plus texture warp/mask merge |
| `governor.c` | source-boundary EMA budget ladder and recovery |

| Op | Notes |
| --- | --- |
| `fg_tensor_alloc` / `fg_tensor_free` | r32f texel buffers, NHWC, channel-fastest |
| `fg_fill_channels`, `fg_copy_channels` | strided channel ranges |
| `fg_conv2d` / `fg_conv2d_raw` | implicit GEMM, stride/pad, ResConv beta residual, LeakyReLU |
| `fg_conv_transpose2d` | four parity convolutions, pixel shuffle folded into the write |
| `fg_resize` / `fg_resize_into` | bilinear, **align_corners=false**, value multiplier |
| `fg_warp` | backward warp, **align_corners=true** + border |
| `fg_add`, `fg_merge` | elementwise; merge applies sigmoid to the mask |

The GEMM: `C[m][n] = bias[n] + sum_k A[m][k] * B[n][k]`, m an output pixel, n an
output channel, k over `(ky, kx, ci)`. `B` is the weight tensor, stored
`[out][kH][kW][in]` and therefore already contiguous in k; `A` is the im2col
gather. One workgroup owns a `BM x BN` block and marches over k in `BK`-sized
chunks staged in shared memory. `pick_tile()` chooses the tile from `cout`
(32x32 / 64x16 / 128x8 / 128x4), always 64 threads.

The transposed convolution decomposes exactly: output row `Y = 2y + py` draws
only on kernel rows `ky ≡ py + 1 (mod 2)` — two of four — reading input row
`(Y + 1 - ky)/2`, which as a 2-tap kernel over `sy = y - pad + a` is
`ky(py, a) = (3 - py) - 2a` with `pad(py) = 1 - py`. So each parity is a 2x2
convolution on the input grid with its own padding, and the four together cover
the output with no wasted work. (One 3x3 convolution with zeros in the unused
taps also works and needs no weight rearrangement, but does 2.25x the MACs.)
The weights need regrouping by parity; the blob does not mark which layers are
transposed, so `net.c` owns that buffer, with biases packed alongside to keep a
single binding.

### Options that exist today

| Option | Default | Notes |
| --- | --- | --- |
| `--frame-gen` | `no` | `no`, `blend`, or learned `rife`. |
| `--frame-gen-threshold` | `0.01` | Vsyncs this close to a source frame present it directly. |
| `--frame-gen-max-ratio` | `3` | Cap on unique images per source frame. |
| `--frame-gen-model` | unset | Required external fp32 RIFE 4.25 blob from `fg-convert-model.py`. |
| `--frame-gen-flow-scale` | `1` | Network pyramid scale, 0.125..1. |
| `--frame-gen-flow-div` | `1` | Complete inference divisor: 1, 2, or 4; output stays full resolution. |
| `--frame-gen-governor` | `yes` | Non-blocking cadence/div budget governor for RIFE. |
| `--frame-gen-budget` | `0.5` | Learned GPU-time fraction of the repeated display interval. |
| `--frame-gen-validate` | unset | Fixture path; runs the forward pass against it at init. |
| `--frame-gen-benchmark` | unset | `WxH[:SCALE][/DIV]`, comma-separated. Times and profiles. |

Shipped defaults are not changed — frame generation is opt-in. The learned mode
requires an explicit model path and never downloads or embeds weights. Changing
the default remains gated by the acceptance manifest (`code_default_errors`),
so `etc/mpv-d3d12.conf` and compiled-in defaults must move together.

---

## 9. Traps — each of these cost real time

**A GLSL `#define` does not continue across a newline.** A prelude macro emitted
as two C string literals each ending in `\n` produces a broken shader and a
syntax error pointing at the *next* line. Keep them on one line.

**D3D12 caps a dispatch at 65535 workgroups per dimension.** A single
full-resolution 4K warp needs 391k. Every op now folds its flat index space into
a 2D grid and unfolds it in the shader via `fg_gridw`, because HLSL has no
`gl_NumWorkGroups` equivalent that survives the SPIR-V translation. This was a
latent bug the whole time — nothing had ever run above 512².

**`pl_shader_custom` emits `#define <your name> <private ident>` in the
prelude**, so descriptor and variable names *are* usable in `body` and `header`.
The older warning about never spelling a descriptor's requested name applies to
raw `sh_desc()` use inside libplacebo, not here. Prelude text is emitted after
those defines and before `header`, so `header` may use prelude macros.

**D3D12 has no specialization constants** (`max_constants = 0`), so a
`compile_time` `pl_shader_const` becomes a literal `const int` in the shader
header. That makes it a genuine compile-time constant — good for unrolling and
for turning division into multiply-shift — but it also means a new shader
variant per distinct value. Keep resolution in *uniforms*, shapes in constants.
Deliberately keep the k-chunk trip count a uniform: a compile-time bound invites
the compiler to fully unroll a loop containing two barriers.

**A tile past the end of the grid must stay harmless, not exit early.** The 2D
fold overshoots by fewer than `grid.h` workgroups. Those produce `m0 >= npix`
and `n0 >= oc`, so every load reads zero and every store is guarded out — which
keeps `barrier()` in unconditional control flow. Do not "optimise" that into an
early return.

**Shared-memory staging does not always pay.** With 4 output channels each
staged value is read four times before being discarded, and the tile that
`pick_tile()` falls back to uses 17.2 KB of shared memory for 64 threads (~20 %
occupancy). Measured: that layer got *slower*. Arithmetic intensity, not
elegance, decides whether to stage.

**The per-vsync timestep is gated on `--interpolation`.** `draw_frame` computes
`want_temporal = opts->interpolation || frame_gen != OFF`. If that gate is ever
narrowed, `pl_queue` reports every frame at timestamp 0, every phase is 0,
synthesis degenerates to presenting real frames — and **playback looks
completely normal**. Only the frame count distinguishes them. That is why
`fg_report()` exists and why `check_frame_gen_active` fails a run reporting 0
synthesized frames.

**Ratio grouping must be in display time.** Quantizing the phase inside each
source frame restarts the grid at every frame boundary — non-uniform cadence,
i.e. exactly the judder the display-locked model exists to remove. It measured
28 synth/s where a clean fraction was expected. Hence `pl_frame_synth.vsync_index`.

**A zero-copy frame has no plane textures before `acquire`.** This caused a real
crash: `pl_render_image_prepare`'s pre-stage reuse check dereferenced
`refp->texture->params.w`. The check now skips the geometry cross-check when the
planes are not mapped. *Residual gap, measured:* that state fires twice in 12 s
on 4K120 content and zero times on the 8K sample, so a `required` acceptance
pattern would be flaky; the honest route is a deterministic unit-level exercise
of the reuse check, not more fixture tuning.

**`PL_ARRAY_GROW` can move `rr->frames`.** `mix_synth` resolves endpoints to
indices, not pointers.

**Every dispatch on `rr->dp` must be preceded by `pass_begin_frame()`.** `fg_dp`
and the ops' own `pl_dispatch` are separate specifically to stay out of this.

**Bulk find-and-replace edits on these files are how the tree ended up broken.**
Two of five replacements in one script did not match and were not asserted, and
a `\n` in a nested Python string became a real newline. If you script an edit,
assert the match count.

---

## 10. Decisions already made — do not redo the research

- **Cooperative Vectors are deprecated.** Retail SM 6.9 (Agility SDK 1.619,
  2026-02-26) shipped Long Vectors, mandatory 16/64-bit and wave ops, DXR 1.2 —
  but *not* the matrix intrinsics.
- **LinAlg Matrix (SM 6.10) is the successor and is preview only** — Agility SDK
  1.720.1-preview, DXC 1.10.2605.2. Needs an Agility redist DLL next to the exe,
  which conflicts with the single-static-exe requirement. **No longer on the
  critical path — see §3.**
- **DirectML is in maintenance mode**, deprecated at Build 2025. Worth one
  measurement as a comparison backend, rejected as the load-bearing layer.
- **Windows ML / ONNX Runtime** is structurally wrong here: CPU-side session,
  own queue, per-inference CPU work, versus "no CPU thread may block".
- **libplacebo's own shader path cannot reach fp16 or DP4a**: `d3d12/gpu_pass.c`
  compiles `cs_5_1` DXBC via `D3DCompile`. Accepted deliberately in exchange for
  a static single binary and a portable correctness baseline. Current weights,
  activations, and accumulation are fp32.
- **fp16 is not implemented.** The model container can identify fp16 blobs, but
  `fg_ops_create` rejects them explicitly because every runtime offset is an
  `r32f` texel index. Any future fp16 backend needs a complete storage/upload/
  shader contract and fresh numerical validation; do not reinterpret half data
  through the current path.
- **`--scale` divides the pyramid** (smaller = cheaper) but leaves the head
  encoder and the per-level warps at full resolution. That is what `div` (§6
  step 1) addresses, and they are independent knobs.
- **Input must be padded** to `max(scale_list) * 4` and cropped back, or the
  block round-trip returns a different resolution and the warp fails outright.
  1080 is not a multiple of 64.
- **A single-spatial-frequency test texture** makes the coarse levels see
  nothing and looks exactly like a broken forward pass. Both the fixture and the
  benchmark's synthetic input are multi-octave.
- `resize` is align_corners=false (`F.interpolate`), `warp` is
  align_corners=true (`grid_sample`). Mixing them shifts the image by a fraction
  of a pixel — soft doubling on fine detail.

### Rejected placements (do not revisit without new information)

- Integer 2x/3x/4x of *video* fps then tscale onto the vsync grid — reintroduces
  the blending artifacts the design removes.
- Frame generation on mapped `pl_frame` planes before libplacebo — duplicates
  YUV/range/chroma/alpha decoding and bypasses the exact PRE provenance shared
  by real frames. PRE itself is already normalized RGB.
- After the full render at display resolution — 4x more expensive in the common
  1080p-on-4K case, and it interpolates baked-in subtitles.
- Out-of-process (VapourSynth / vs-mlrt) — CPU threads, IPC, extra copies.

---

## 11. Open questions

- Does `div` cost visible quality on real 4K content, and at what value? This is
  the one that decides whether the plan works, and it is a *look at it*
  question, not a PSNR one.
- How much of the 1–3 %-of-peak gap the two untried GEMM changes actually
  recover. §5 assumes a lot; nothing has been measured.
- Whether the full-resolution tail on textures with hardware bilinear really
  gets near its bandwidth floor under a user-authorized manual profile.
- Whether PQ-encoded HDR input degrades RIFE quality enough to need per-transfer
  normalization or a separate model variant.
- A non-blocking scene-cut detector and GPU-side real/synth selection policy.
- Whether `--frame-gen` should ever become a shipped default. Deferred, and
  gated by the acceptance defaults manifest.
- Whether weights should remain explicitly external or gain an opt-in hashed
  package. Runtime download remains out of scope; CI already generates a full
  deterministic zero-weight model locally.
- Whether an accelerated LinAlg/other matrix backend can close the gap while
  retaining the portable libplacebo path and single-queue behavior.

## Repo state

Both repos are **local only, nothing pushed**.

| Repo | Commit | What |
| --- | --- | --- |
| libplacebo | `6473161e14` | pool the pre-stage composite texture |
| libplacebo | `0413eacd9b` | `pl_frame_synth` hook replacing the frame mixer |
| libplacebo | `741d9a4c34` | ratio cap on a display-time grid |
| libplacebo | `6c3eb42518` | synthesis status/info reporting and signature-keyed cache reuse |
| mpv | `9f0653f60c` | forward pass validated on GPU |
| mpv | `c266756416` | profiling (superseded — its conclusion was wrong, §3) |
| mpv | `bb556a63e9` | register-tiled convolution (superseded) |
| mpv | `34a6d78930` | previous hand-off |
| mpv | `ed0e2f76bd` | **coalesce the convolution, profile per dispatch** |
| mpv | `f411b6dd4b` | **split the op module, benchmark at a real resolution** |
| mpv | `10eab1dd76` | **transposed convolution as four parity convolutions** |
| mpv | `afd2917fea` | reduced-resolution inference and validation plumbing |
| mpv | `50a3bfeb73` | **complete learned RIFE playback, governor, diagnostics, tests, and docs** |

`subprojects/libplacebo` is a separate git repo on branch `d3d12`; the parent
does not track its commit. The standalone checkout and the nested checkout are
both at the identical `6c3eb4251841849576b263054f493ae25a5c7d37` commit.

Local/generated artifacts deliberately excluded from the source commits:
`rife425.safetensors` (22.7 MB upstream weights), `rife425.fgm` (the converted
runtime model), the locally regenerated `fx512.bin` / `fx512s05.bin`, the new
`fx512d2.bin` / `fx512d4.bin`, and Python bytecode under `TOOLS/fg/__pycache__`.
The fixture files were useful for validation but are not release payloads.

### Gates run on 2026-08-09

- `python TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode full
  --extended --no-benchmarks --timeout 300 --input
  "av1=X:\2026-06-06 00-59-32.mkv" --output
  build/d3d12-acceptance.json`: **55/55 functional cases passed**, zero skipped,
  static zero-copy audit passed, and no benchmarks ran. This includes native
  D3D12VA `frame-gen-rife`, missing-model fallback, blend, ratio-cap-off,
  prepare/zero-copy, renderer lifecycle/cache invalidation, HDR peak resets,
  post-seek A/V sync, and all ICC/HDR output cases.
- The documented `testvideo/8k60fpshdr.mp4` was not present on any available
  drive. The explicit substitute above is AV1, 3840x2160, 120 fps, 10-bit
  4:2:0, BT.2020/PQ HDR, with audio and a 194.241 s duration. The earlier
  3.3-second capture could not complete the gate's 30/90/150-second seek cases;
  this longer capture is the only deviation from the prescribed command.
- `meson test -C build -t 2`: **257/257 passed**. This includes `fg-model` and
  the governor's downshift, disabled-probe recovery, cadence-repeat, and source
  ratio-reset coverage.
- Standalone libplacebo: `ninja -C build` passed; Meson tests reported **11
  passed, 1 environment skip** (`opengl_surfaceless`), 0 failed.
- Independent real-model buffer validation passed at flow div 1, 2, and 4.
  Texture-bridge validation passed at the same divisions; the largest observed
  max difference was about `5e-5` against the `1e-3` tolerance.
- The full hardware gate used the real local `rife425.fgm`, not the deterministic
  zero-weight acceptance fallback. No manual/timed benchmarks were run.

## Last verified

2026-08-09, mpv `50a3bfeb73fe79b9a616fa8f076fdfa8514d313f` and libplacebo
`6c3eb4251841849576b263054f493ae25a5c7d37`. The tree builds; unit, standalone,
numerical, texture, and full native-D3D12VA acceptance gates above are green.
Human visual comparison of div 1/2/4 and performance benchmarking remain open
by design; neither is implied by the automated numerical/runtime results.
