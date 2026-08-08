# Frame generation — hand-off

Rewritten 2026-08-08 (previous revision 2026-08-06). Standalone: everything
needed to resume this work in a fresh session. `llm-wiki/frame-generation.md`
holds the longer design rationale — this document is "where we are, what to do
next, and what will waste your time", and is self-contained without it.

**One-line state:** RIFE 4.25 runs on the GPU and still matches the numpy
reference. The forward pass at 4K went from an assumed ~550 ms to a measured
142 ms to **108 ms** this session, by fixing two kernels. It is still ~100x
away from the budget, it is still not wired into playback, and **the working
tree does not compile** — see §2.

**If you read nothing else: §3. The previous hand-off's central conclusion —
"the compute-shader path cannot reach the budget, pick a tensor-core backend or
cut scope" — was wrong, and is now retracted with measurements. But the revised
projection still does not reach the budget either, and §5 says where the
remaining gap actually is.**

---

## 1. Start here

```powershell
# Every build/test command must run through this. See section 4.
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "ninja -C build mpv.exe mpv.com"
```

```powershell
# Time and profile the forward pass at a real resolution
build\mpv.com --no-config --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 `
  --hwdec=d3d12va --frame-gen=blend --frame-gen-model=rife425.fgm `
  --frame-gen-benchmark=3840x2160:0.5 --length=1 --ao=null --msg-level=all=info `
  "H:\forti\<capture>.mkv"
```

---

## 2. FIRST: the tree does not build

Three commits landed and are clean. On top of them sits **uncommitted,
incomplete work** on the reduced-resolution inference path (§6 step 1).

```
 M TOOLS/fg-reference.py      flow_div plumbing + fixture v2   (complete)
 M TOOLS/fg/ifnet.py          flow_div in the reference        (complete)
 M video/out/fg/net.c         flow_div in the graph            (one broken line)
 M video/out/fg/net.h         signatures                       (complete)
 M video/out/vo_gpu_next.c    benchmark /DIV parsing           (NOT applied)
```

Two build errors, both mechanical. A bulk-edit script wrote a raw newline where
a `\n` escape belonged, and one replacement silently did not match.

**Error 1** — `video/out/fg/net.c:663`, inside `fg_net_validate`. A string
literal is split across a real newline:

```c
                "reference and the comparison below is not exact
",
```

must become

```c
                "reference and the comparison below is not exact\n",
```

**Error 2** — `video/out/vo_gpu_next.c:3446`, in `fg_run_benchmark`.
`fg_net_benchmark` now takes `(ops, w, h, scale, div, iterations)` but the call
site still passes five arguments. The intended edit, which parses an optional
`/DIV` suffix so the spec is `WIDTHxHEIGHT[:SCALE][/DIV]`:

```c
        int w = 0, h = 0, div = 1;
        float scale = 1.0f;
        bstr dims = item, divs;
        if (bstr_split_tok(item, "/", &dims, &divs) &&
            bstr_sscanf(divs, "%d", &div) != 1)
        {
            div = 0;
        }
        // Two conversions means no ":SCALE" was given, which is fine.
        int n = bstr_sscanf(dims, "%dx%d:%f", &w, &h, &scale);
        if (n < 2 || w <= 0 || h <= 0 || !(scale > 0) || div < 1) {
            MP_ERR(vo, "frame generation: cannot parse benchmark point "
                   "'%.*s', expected WIDTHxHEIGHT[:SCALE][/DIV]\n",
                   BSTR_P(item));
            continue;
        }
        fg_net_benchmark(p->fg_ops, w, h, scale, div, 5);
```

**Also stale: the two fixtures in the repo root.** The fixture format was
bumped `FGFIX001` → `FGFIX002` (adds `u32 flow_div` at byte 24, header 24 → 28
bytes). `fx512.bin` and `fx512s05.bin` on disk are v1 and will be rejected.
Regenerate them (§7) before believing any validation result.

**Nothing in the uncommitted work has been run.** The reduced-resolution path
compiles nowhere, has never executed, and its numbers in §5 are projections, not
measurements. Treat step 1 of §6 as "written, unverified".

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
measurements below are on the RTX 5090; a 5070 is roughly **29 %** of its fp32
throughput, so the 5090-equivalent budget is **0.6–0.9 ms**.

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

## 6. What to do next — ordered

### Step 0 — make it build, and re-validate

Apply the two fixes in §2, regenerate the fixtures (§7), and confirm
`validation PASSED` at both scales plus `meson test -C build -t 2`. Nothing
below is meaningful until the reference comparison is green again.

### Step 1 — finish reduced-resolution inference (written, unverified)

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

Then measure `3840x2160:0.5/2` and `3840x2160:0.5/4` and **look at the quality**,
not only the clock — this is the step that trades picture for speed. Compare
against `div=1` output on real content before accepting a default.

### Step 2 — the convolution's second round

Only after step 1, because step 1 changes which layers matter. The two untried
ideas are in §5. Re-profile before choosing; the ranking has now changed twice
under exactly this assumption.

`conv_transpose2d 1920x1088 16->4` deserves specific attention: it *regressed*
from 19.4 to 27.8 ms in the rewrite. With 4 output channels the shared-memory
staging is read four times before being discarded, so it cannot pay for itself,
and `pick_tile()` already degrades to a 128x4 tile using 17.2 KB of shared
memory — about 20 % occupancy. The honest fix is a no-staging variant for tiny
`cout` (which is what the old gather kernel effectively was). At `div=4` this
layer drops to ~1.7 ms, so decide with the step-1 profile in hand.

### Step 3 — textures, and the playback bridge

Move the full-resolution tail off r32f texel buffers onto RGBA textures with
hardware bilinear sampling (§5). This is also what `--frame-gen=rife` needs:
`mix_synth()` hands the synthesizer `pl_tex` composites and wants a `pl_tex`
back, so a tensor↔texture seam has to exist regardless.

Then wire the synthesizer: `fg_synth_rife()` alongside `fg_synth_blend()` in
`vo_gpu_next.c`, plus a `rife` choice on `--frame-gen`. Note the pre-stage
composite is in the source's **own representation, usually YUV**, so the bridge
owes a YUV→RGB conversion in and back out; RIFE wants RGB in [0, 1]. HDR arrives
PQ/HLG-encoded and therefore bounded 0–1, so there is deliberately no HDR
special case — see §8.

### Step 4 — governor and tiers

Read the FG timestamp ring plus libplacebo's pass timers, EMA, compare against
`--frame-gen-budget` times the frame budget from the D3D12 sync estimator.
Escalate only at source-frame boundaries with hysteresis: raise `k` → raise
`div` → drop model tier → disable synthesis. Never stall. `p->fg_timer` and
`fg_report()` already do the non-blocking measurement half.

Note the project rule: reducing the *flow estimation* working scale is
legitimate; reducing output resolution or precision as a performance workaround
is not. `div` is the former — the output stays full resolution.

### Step 5 — gates, perfprofiling, docs

Acceptance cases per synthesizer, perfprofiling columns (`fg_us`, `fg_ratio`,
`fg_k`, `fg_synth`, `fg_repeat`, `fg_passthrough`, `fg_cut`, `fg_fallback`,
`fg_tier`), `DOCS/`, `llm-wiki/frame-generation.md`, and the defaults decision.
**Re-run the full hardware gate once `--frame-gen=rife` is wired** — it has not
been run since the network landed.

---

## 7. How to validate — do this first, every time

```powershell
# One-off: the weights (MIT, code and weights). Already downloaded to the repo
# root this session as rife425.safetensors / rife425.fgm.
curl -L -o rife425.safetensors `
  https://huggingface.co/mlx-community/RIFE-4.25/resolve/main/model.safetensors
python TOOLS/fg-convert-model.py rife425.safetensors -o rife425.fgm

# Fixtures - REGENERATE, the ones on disk are the old v1 format
python TOOLS/fg-reference.py --model rife425.fgm --dump-fixture fx512.bin `
  --size 512 --scale 1.0 -t 0.5
python TOOLS/fg-reference.py --model rife425.fgm --dump-fixture fx512s05.bin `
  --size 512 --scale 0.5 -t 0.5
# and for step 1:
python TOOLS/fg-reference.py --model rife425.fgm --dump-fixture fx512d4.bin `
  --size 512 --scale 1.0 -t 0.5 --flow-div 4

# Run the GPU against one
build\mpv.com --no-config --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 `
  --hwdec=d3d12va --frame-gen=blend --frame-gen-model=rife425.fgm `
  --frame-gen-validate=fx512.bin --length=2 --ao=null --msg-level=all=info <clip>
```

Last known-good: `validation PASSED - max |diff| 9.537e-07` (512², scale 1.0)
and `1.311e-06` (scale 0.5), tolerance 1e-3. **Any change to the ops or the
graph must keep this passing.** It is the only check that catches a forward pass
that is wrong but plausible-looking.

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
decode -> map -> [PRE: pass_read_image]  -> pre_tex (source res, YUV repr, source TRC)
                          |
                          +-- mix_synth(): prev/next composites + phase -> synth_tex
                          |
                 [POST: pass_scale_main -> pass_convert_colors -> tone map -> overlays]
                          |
                 [mixer bypassed] -> pass_output_target (dither, present)
```

PRE output is source resolution, plane-merged, debanded, chroma-upscaled, and
still in the source's own representation (usually YUV) and transfer.
Consequences the whole design leans on: real and synthesized frames have
identical provenance, so no alternating-frame flicker; HDR arrives PQ/HLG-encoded
and therefore bounded 0–1, so **there is no HDR special case**; every pixel
format has already been normalized away; and it is upstream of `draw_overlays`,
so `--blend-subtitles=video` overlays are never interpolated.

### libplacebo (`subprojects/libplacebo/src/renderer.c`)

| Symbol | Role |
| --- | --- |
| `struct pre_slot`, `pre_pool[PRE_POOL_MAX]` | pool of pre-stage composites |
| `pre_pool_cap()` | 1 normally, 2 when `frame_synth` is set |
| `pre_find` / `pre_acquire` / `pre_orphan` / `pre_invalidate` | pool lifecycle |
| `rr->pre_pin` | signature `pre_acquire` may never evict |
| `mix_synth()` | the synthesis path; returns DONE / PASSTHROUGH / FAILED |
| `rr->synth`, `rr->synth_tex` | the synthesized frame, outside `rr->frames` |
| `cached_frame.pre_external` | "not pool-owned, trust it" |
| `rr->synth_key`, `rr->synth_group` | redraw reuse, vsync-group reuse |

Public API is `struct pl_frame_synth` in `src/include/libplacebo/renderer.h`,
referenced from `pl_render_params.frame_synth`. When set, `frame_mixer` is
ignored.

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
| `net.c` | the IFNet graph, validation, benchmark |
| `model.c` | weight blob parsing |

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
| `--frame-gen` | `no` | `no` or `blend`. New synthesizers become new choices. |
| `--frame-gen-threshold` | `0.01` | Vsyncs this close to a source frame present it directly. |
| `--frame-gen-max-ratio` | `3` | Cap on unique images per source frame. |
| `--frame-gen-model` | unset | Path to a blob from `fg-convert-model.py`. |
| `--frame-gen-validate` | unset | Fixture path; runs the forward pass against it at init. |
| `--frame-gen-benchmark` | unset | `WxH[:SCALE][/DIV]`, comma-separated. Times and profiles. |

There is deliberately **no `--frame-gen=rife` yet**. Shipped defaults are not
changed — frame generation is opt-in, and changing that is gated by the
acceptance manifest (`code_default_errors`), so `etc/mpv-d3d12.conf` and the
compiled-in defaults must move together.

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
  a static single binary. fp16 was *measured* to be safe, not required: fp16
  storage is lossless here and fp16 activations with fp32 accumulate cost at
  most 4.4e-3 px of flow.
- **Precision verdict (measured, do not re-derive):** the GPU may use fp16
  storage with fp32 accumulators. The upstream model card's "fp16-sensitive"
  warning is about full-fp16 accumulation. The runtime currently **refuses** an
  fp16 blob outright, because every offset is a texel index into an r32f buffer
  and a half blob would be read at the wrong stride — a wrong picture rather
  than an error.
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
- Frame generation on the mapped `pl_frame` planes before libplacebo — real
  frames debanded in YUV, synthesized ones in RGB, alternating at video rate.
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
  gets near its bandwidth floor.
- Whether PQ-encoded HDR input degrades RIFE quality enough to need per-transfer
  normalization or a separate model variant.
- Whether `--frame-gen` should ever become a shipped default. Deferred, and
  gated by the acceptance defaults manifest.
- Pin the weights as a wrap with a hash instead of a manual download, and
  generate a `tiny` model for CI.

## Repo state

Both repos are **local only, nothing pushed**.

| Repo | Commit | What |
| --- | --- | --- |
| libplacebo | `6473161e14` | pool the pre-stage composite texture |
| libplacebo | `0413eacd9b` | `pl_frame_synth` hook replacing the frame mixer |
| libplacebo | `741d9a4c34` | ratio cap on a display-time grid |
| mpv | `7ee6c21e78` | forward pass validated on GPU |
| mpv | `4eda1bc5b3` | profiling (superseded — its conclusion was wrong, §3) |
| mpv | `412735aac2` | register-tiled convolution (superseded) |
| mpv | `3914e15c87` | previous hand-off |
| mpv | `c0eabb1d85` | **coalesce the convolution, profile per dispatch** |
| mpv | `f99b224b7e` | **split the op module, benchmark at a real resolution** |
| mpv | `7de526277d` | **transposed convolution as four parity convolutions** |

`subprojects/libplacebo` is a separate git repo on branch `d3d12`; the parent
does not track its commit, so commit in both independently. libplacebo was not
touched this session.

Untracked in the repo root and deliberately not committed: `rife425.safetensors`
(22.7 MB upstream weights), `rife425.fgm` (converted blob), `fx512.bin`,
`fx512s05.bin` (stale v1 fixtures — regenerate).

**Gates: not re-run this session.** The last known-good figures are from
2026-08-06 — full hardware functional acceptance 53/53, `meson test` 264/264,
WARP extended 52/52. The network is still not reachable from playback, so those
should be unaffected, but the tree does not currently build and nothing has been
re-confirmed since.

## Last verified

2026-08-08. GPU forward pass validated against the numpy reference at
**9.537e-07** (512², scale 1.0) and **1.311e-06** (scale 0.5), tolerance 1e-3,
as of commit `7de526277d`. Everything after that commit is unverified and
uncompiled.
