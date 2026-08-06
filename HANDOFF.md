# Frame generation — hand-off

Written 2026-08-06. Standalone hand-off: everything needed to resume this work in a
fresh session. `llm-wiki/frame-generation.md` holds the longer design rationale and
decision record — this document is the "where we are, what to do next, and what will
waste your time" side, and is self-contained enough to work from without it.

**One-line state:** RIFE 4.25 runs on the GPU and its output matches the numpy
reference to 5.4e-07, so the network is *correct*. It is not yet wired into
playback, and it is far too slow — about 550 ms per 4K frame against a 2-3 ms
budget. The only synthesizer reachable from mpv today is still `--frame-gen=blend`,
which creates no new motion.

**If you read nothing else: the next decision is not more micro-optimisation of
the compute shaders — see §7.**

---

## 1. Start here

```powershell
# Every build/test command must run through this. See section 3.
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "ninja -C build mpv.exe mpv.com"
```

```powershell
# See it work (4K/120 content; --speed=0.5 makes it an effective 4K60)
build\mpv.com --no-config --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 `
  --hwdec=d3d12va --video-sync=display-resample --frame-gen=blend `
  --msg-level=all=info,vo/gpu-next=v <clip>
```

Look for `frame generation: N frames in 1.00 s (N/s), GPU X us/frame`. If N is 0,
synthesis is silently doing nothing — see the trap in section 7.

---

## 2. State as of hand-off

Both repositories are clean and committed **locally only** (nothing pushed).

| Repo | Commit | What |
| --- | --- | --- |
| libplacebo | `6473161e14` | pool the pre-stage composite texture |
| libplacebo | `0413eacd9b` | `pl_frame_synth` hook replacing the frame mixer |
| libplacebo | `741d9a4c34` | ratio cap on a display-time grid |
| mpv | `5986461dd1` | design document |
| mpv | `e6b073275a` | `--frame-gen` wiring in `vo_gpu_next` |
| mpv | `cd772fbf7d` | ratio cap, acceptance cases, light hwdec fixture |
| mpv | `4983459cc6` | this document + `TOOLS/dev-shell.ps1` |
| mpv | `82b306cb23` | phase 0: model converter + numpy IFNet reference |
| mpv | `3152ced862` | phase 0 fixes: pyramid padding, `--scale` direction |
| mpv | `d88faed212` | weight blob loader + unit test |
| mpv | `8cb5054fa9` | GPU tensor storage (texel buffers), compute self-test |
| mpv | `3fc2e30a79` | conv2d on GPU, validated against a C reference |
| mpv | `665d9e60a8` | conv_transpose/resize/warp/add, all validated |
| mpv | `cae5cfe475` | IFNet graph |
| mpv | `7ee6c21e78` | **forward pass validated on GPU** (5.4e-07 vs reference) |
| mpv | `a90f3a013a` | forward-pass timing |
| mpv | `4eda1bc5b3` | profiling: the bottleneck is load-issue rate |
| mpv | `412735aac2` | register-tiled convolution (1.26x, mixed) |

`subprojects/libplacebo` is a separate git repo on branch `d3d12`; the parent does
not track its commit (no submodule), so commit in both independently.

**Gates last run, all green:**

- full hardware functional acceptance — **53/53**, 0 skipped, 0 setup errors,
  zero-copy checks clean
- `meson test -C build -t 2` — **264/264**
- WARP extended acceptance — 49/49 before the frame-gen cases were added, 52/52 with

### Options that exist today

| Option | Default | Notes |
| --- | --- | --- |
| `--frame-gen` | `no` | `no` or `blend`. New synthesizers become new choices here. |
| `--frame-gen-threshold` | `0.01` | Vsyncs this close to a source frame present it directly. |
| `--frame-gen-max-ratio` | `3` | Cap on unique images per source frame. |
| `--frame-gen-model` | unset | Path to a weight blob from `fg-convert-model.py`. |
| `--frame-gen-validate` | unset | Path to a fixture from `fg-reference.py --dump-fixture`; runs the forward pass against it at init and logs the max/mean difference. |

There is deliberately **no `--frame-gen=rife` yet**: the network is validated but
not wired to playback, and offering the choice before the colour path exists would
just produce wrong pixels.

Shipped defaults (`etc/mpv-d3d12.conf` + the compiled-in option defaults) are
**not** changed — frame generation is opt-in. Changing that is gated by the
acceptance manifest (`code_default_errors`), so the file and the code defaults must
move together.

---

## 3. Build environment — read before anything else

`TOOLS/dev-shell.ps1` reproduces the environment `build-release.py` constructs.
**Use it for every ninja / meson / acceptance invocation.** A plain shell is missing
NASM, the python3 shim, the real `cargo.exe`, and the compiler variables.

This matters more than it sounds. An incomplete PATH does not fail where the problem
is. Meson regeneration dies inside the aom CMake subproject with
`CMAKE_ASM_NASM_COMPILER "nasm" is not a full path and was not found in the PATH`,
which reads like a CMake/Meson bug. **The project notes recorded this for a while as
"Meson build.ninja regeneration hangs on this machine — do not edit meson.build".
That is wrong and now corrected.** Regeneration works; `meson.build` may be edited;
new source files can be added normally. Never hand-edit `build/.ninja_log` to dodge
it, which is what the old note suggested.

Getting the environment right also fixed the two libxml2 shell tests that used to
fail with exit 127 — they just needed `sh` from Git's `usr\bin`.

Commands:

```powershell
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "ninja -C build mpv.exe mpv.com"
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "meson test -C build -t 2"

# WARP matrix (no media needed) - ordinary-change gate
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "python TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode warp --extended --timeout 180 --output build/d3d12-acceptance.json"

# Full hardware functional acceptance - the gate for anything touching
# sync/timing, renderer, swapchain or hwdec. Frame generation always touches
# these, so this is the gate for this work. Takes a while.
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "python TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode full --extended --no-benchmarks --timeout 300 --input av1=testvideo/8k60fpshdr.mp4 --output build/d3d12-acceptance.json"

# Just the frame-gen cases while iterating
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "python TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode hardware --no-retry --timeout 300 --case-filter frame-gen --input av1=testvideo/8k60fpshdr.mp4 --output build/fg.json"
```

Results are JSON: check `.passed`, and `.functional_cases[] | select(.passed|not)`.
Acceptance opens real mpv windows on the working desktop with focus. Do not run the
sync-sensitive gates while a fullscreen VRR game is on the test monitor.

Benchmarks are **manual and user-run**. Never run `--mode full` without
`--no-benchmarks`, and never `--benchmark-only`.

### Test media

- `testvideo/8k60fpshdr.mp4` — the documented `--input av1=` gate fixture.
- `H:\forti\<capture_*.mkv>` — 3840x2160 @ 120 fps AV1 capture, the user's real
  content. **The filename rotates**; enumerate the directory, do not hardcode it.
  This is the clip that reproduces frame-generation timing issues.
- Never measure added GPU work at native 4K120 — that clip is already saturated
  without any new feature (35 output drops in 10 s). Use `--speed=0.5` for an
  effective 4K60, where differences become attributable.

---

## 4. Architecture as implemented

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

PRE output is source resolution, plane-merged, debanded, chroma-upscaled, and still
in the source's own representation (usually YUV) and transfer. Consequences that the
whole design leans on:

- real and synthesized frames have identical provenance, so no alternating-frame
  flicker;
- HDR arrives PQ/HLG-encoded — bounded 0-1 and roughly perceptual — so **there is no
  HDR special case**;
- every pixel format has already been normalized away;
- it is upstream of `draw_overlays`, so `--blend-subtitles=video` overlays are never
  interpolated.

### libplacebo (`subprojects/libplacebo/src/renderer.c`)

| Symbol | Role |
| --- | --- |
| `struct pre_slot`, `pre_pool[PRE_POOL_MAX]` | pool of pre-stage composites |
| `pre_pool_cap()` | 1 normally, 2 when `frame_synth` is set |
| `pre_find` / `pre_acquire` / `pre_orphan` / `pre_invalidate` | pool lifecycle |
| `rr->pre_pin` | signature `pre_acquire` may never evict (the sibling endpoint) |
| `mix_synth()` | the synthesis path; returns DONE / PASSTHROUGH / FAILED |
| `rr->synth`, `rr->synth_tex` | the synthesized frame, deliberately outside `rr->frames` |
| `cached_frame.pre_external` | "this composite is not pool-owned, trust it" |
| `rr->synth_key`, `rr->synth_group` | redraw reuse, and vsync-group reuse |

Public API is `struct pl_frame_synth` in `src/include/libplacebo/renderer.h`
(`synth` callback, `priv`, `threshold`, `max_ratio`, `vsync_index`), referenced from
`pl_render_params.frame_synth`. When set, `frame_mixer` is ignored.

**Every failure mode falls back to presenting a real frame.** No bracketing pair, a
vsync on a source frame, a declining callback, a failed allocation — all return
PASSTHROUGH or FAILED and the ordinary path runs. Synthesis can degrade smoothness,
never correctness. Keep this property.

### mpv (`video/out/vo_gpu_next.c`)

- `fg_synth_blend()` — the reference synthesizer, a `pl_shader_custom` linear blend
  on its own `pl_dispatch` (`p->fg_dp`, deliberately not `rr->dp`, whose info
  callback points at the renderer's current pass).
- `fg_report()` — rate-limited activity line; drains `p->fg_timer` non-blockingly.
- `want_temporal` in `draw_frame` — enables the vsync-relative PTS for either
  consumer. Without this every phase is 0. See section 7.
- `p->fg_vsync` — display-time counter for the ratio cap, ticked once per presented
  vsync, never on out-of-band redraws.

### Pacing

Synthesis happens on the **display grid**: mpv's `frame->ideal_frame_vsync`
(`video/out/vo.c`, advanced per vsync) becomes `qparams.pts`, which is the exact
source timestamp wanted for this vsync — that value *is* the interpolation phase.
`--interpolation` is force-disabled while frame generation is active.

`--frame-gen-max-ratio` holds one image for `k` whole vsyncs. **The grouping is
anchored in display time, not per source frame** — see section 7. Verified cadence:
144 / 72 / 48 unique images per second for k = 1 / 2 / 3.

---

## 5. The budget — this constrains the network more than anything else

Measured on the RTX 5090 / 144 Hz rig at effective 4K60, 20 s runs:

| | output drops | mistimed | `rnd` avg | `rnd` p95 |
| --- | --- | --- | --- | --- |
| `--frame-gen=no` | 21 | 11 | 288 us | 250 us |
| `--frame-gen=blend` | 15 | 15 | 799 us | 1000 us |
| `--frame-gen=blend --frame-gen-max-ratio=2` | 15 | 15 | 442 us | 750 us |

Decomposed via the activity report (132 synthesized frames/s of 144 vsyncs):

| Component | 4K, RTX 5090 |
| --- | --- |
| synthesis dispatch (trivial blend) | **155 us** |
| extra POST per synthesized frame (EWA scale + tone map) | **~355 us** |

The POST cost is **fixed overhead no matter how cheap the network is**, because every
synthesized frame is a new image that must be scaled and tone mapped. It is exactly
what the ratio cap buys back.

**The target is 4K60 usable on an RTX 5070 with other shader load active** (jinc
scaling, tone mapping) — the user's stated requirement. A 5070 is roughly 29 % of a
5090's fp16 SIMT throughput, so the plumbing alone lands near 1.2 ms there. Against a
120 Hz budget (8.33 ms, 80 % rule -> 6.7 ms) with EWA and tone mapping already
consuming part of it, **the network's own budget at 4K is roughly 2-3 ms.**

That single number rules out a full-resolution RIFE pyramid and forces the
low-resolution-flow + tiny-full-resolution-fusion split. It probably also makes the
int8/DP4a path mandatory rather than optional at 4K, not the "nice to have" the
original design assumed. Design phase 2 against 2-3 ms at 4K, not against "RIFE is
real-time at 1080p".

---

## 6. What to do next

Ordered. Each step should end green on the full hardware gate before the next.

### Phase 0 — model tooling and a reference — **DONE** (`82b306cb23`, `3152ced862`)

- `TOOLS/fg/safetensors.py` reads the upstream weights with numpy only (no torch).
- `TOOLS/fg/blob.py` is the runtime format; can emit a C array so the weights link
  into `mpv.exe`. fp32 22.7 MB / fp16 11.3 MB.
- `TOOLS/fg/ifnet.py` is the full RIFE 4.25 forward pass in numpy — **the ground
  truth phase 2 is validated against**.
- `TOOLS/fg-convert-model.py`, `TOOLS/fg-reference.py --selftest`.

Weights: `https://huggingface.co/mlx-community/RIFE-4.25/resolve/main/model.safetensors`
(MIT, code *and* weights; 22.6 MB fp32 safetensors, no torch needed to read).
Still to do: pin it as a wrap with a hash instead of a manual download, and
generate a `tiny` model for CI.

Measured with the real weights at 512px (`--selftest`):

| `--scale` | flow error | interp PSNR | blend PSNR |
| --- | --- | --- | --- |
| 1.0 | 0.144 px | 62.3 dB | 41.4 dB |
| 0.5 | 0.432 px | 53.5 dB | 41.4 dB |
| 0.25 | 0.341 px | 48.2 dB | 41.4 dB |

**Precision verdict (measured, do not re-derive):** fp16 weight storage is
lossless here, and fp16 activations with fp32 accumulate — what a packed-math GPU
kernel does — cost max 4.4e-3 px of flow and 5.7e-4 of output. So the GPU may use
fp16 storage with fp32 accumulators. The upstream model card's "fp16-sensitive"
warning is about full-fp16 accumulation, not this.

Three traps already hit and fixed in the reference; the GPU port must respect all
three:

1. **`--scale` divides the pyramid.** Smaller = more downsampling = cheaper.
2. **Input must be padded** to `max(scale_list) * 4` and the result cropped back,
   or the block round-trip returns a different resolution and the warp fails
   outright. 1080 is not a multiple of 64, so this is not a test-only concern.
3. A single-spatial-frequency test texture makes the coarse levels see nothing and
   looks exactly like a broken forward pass. The fixture is multi-octave now.

### Phase 2 — GPU tensor runtime — **IN PROGRESS** (`8cb5054fa9`, `3fc2e30a79`)

Decision made and validated: the network runs on **libplacebo's compute dispatch**,
not a bespoke D3D12/DXIL module. Backend-agnostic, far less code, and libplacebo
handles PSO caching and descriptor binding. fp16 and wave ops are given up for now
(the D3D12 backend compiles `cs_5_1` DXBC), which is acceptable because fp16 was
measured to be *safe*, not *required*. A DXIL port is a later contained
optimisation against a validated reference.

**Storage: texel buffers, not SSBOs, and this is load-bearing.** libplacebo emits
an SSBO variable as `type name[dim_a];` with the length baked into the shader
(`dispatch.c` `add_var`) and has no unsized-array form, so an SSBO would mean a
shader recompile per tensor size. A texel buffer declares no length at all.
Reads bind `PL_DESC_BUF_TEXEL_UNIFORM` (`samplerBuffer`/`texelFetch`), writes
`PL_DESC_BUF_TEXEL_STORAGE` (`imageBuffer`/`imageStore`); splitting them also
avoids typed UAV *load*, which D3D12 only guarantees for 32-bit single-component
formats — hence r32f. Cap is `max_buffer_texels` = 2^27 on D3D12.

Buffers need `.uniform` **and** `.storable`, plus `.host_writable`/`.host_readable`
for staging. Each of those was found by the self-test failing, not by reading docs.

**The op set is complete, every op is validated, and the assembled network
reproduces the numpy reference.** `video/out/fg/`:

| Op | Notes |
| --- | --- |
| `fg_tensor_alloc` / `fg_tensor_free` | r32f texel buffers, NHWC, channel-fastest |
| `fg_fill_channels`, `fg_copy_channels` | strided channel ranges |
| `fg_conv2d` / `fg_conv2d_raw` | stride/pad, ResConv beta residual, LeakyReLU, 4x4 register tiling |
| `fg_conv_transpose2d` | 4x4 s2 p1, pixel shuffle folded into the write |
| `fg_resize` / `fg_resize_into` | bilinear, **align_corners=false**, value multiplier |
| `fg_warp` | backward warp, **align_corners=true** + border |
| `fg_add`, `fg_merge` | elementwise; merge applies sigmoid to the mask |

`net.c` assembles them into RIFE 4.25 and `fg_net_run` is **validated**:

```
max |diff| 5.364e-07, mean 4.630e-08   (128x128 vs TOOLS/fg-reference.py)
```

### How to re-run that validation — do this first, every time

```powershell
# 1. one-off: get the weights (MIT, code and weights)
curl -L -o rife425.safetensors `
  https://huggingface.co/mlx-community/RIFE-4.25/resolve/main/model.safetensors
python TOOLS/fg-convert-model.py rife425.safetensors -o rife425.fgm

# 2. make a fixture (input pair + reference output)
python TOOLS/fg-reference.py --model rife425.fgm --dump-fixture fx.bin `
  --size 512 --scale 1.0 -t 0.5

# 3. run the GPU against it
build\mpv.com --no-config --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 `
  --hwdec=d3d12va --frame-gen=blend --frame-gen-model=rife425.fgm `
  --frame-gen-validate=fx.bin --length=2 --ao=null --msg-level=all=info <clip>
```

It logs the forward-pass time and `validation PASSED/FAILED`. **Any change to the
ops or the graph must keep this passing.** It is the only check that catches a
forward pass that is wrong but plausible-looking.

`fg_ops_create` additionally self-tests the compute path and **refuses to start if
it fails** — each op against an independent implementation (the transposed conv
against a *scatter*-form reference, since the shader is a gather; the warp against
an exact integer shift including border clamp). It has caught five real bugs.
Extend it with every new op.

Conventions the reference depends on: `resize` is align_corners=false
(`F.interpolate`), `warp` is align_corners=true (`grid_sample`). Mixing them shifts
the image by a fraction of a pixel — soft doubling on fine detail. The warp's
normalized-grid round trip cancels, so it reduces to `ix = x + flow.x`.

## 7. Performance — read before optimising anything

Measured on the RTX 5090, second run (shader compilation excluded), readback
included so it is the true end-to-end cost of one synthesized frame:

| Size | scale | Time |
| --- | --- | --- |
| 128x128 | 1.0 | 8.8 ms |
| 512x512 | 1.0 | 36.5 ms |
| 512x512 | 0.5 | 22.9 ms |

512² → 4K is ~32x the pixels, so scale 0.5 extrapolates to roughly **550 ms per
frame against a 2-3 ms budget**. That is two to three orders of magnitude, not a
tuning gap.

Per-shader GPU time at 512x512 scale 1.0:

| Shader | Total | Calls |
| --- | --- | --- |
| `fg conv2d` | 37.8 ms | 58 |
| `fg conv_transpose2d` | 8.5 ms | 13 |
| `fg resize into` | 0.8 ms | 81 |
| `fg warp` | 0.5 ms | 31 |
| add / fill / merge | < 0.2 ms | 24 |

**There is no per-dispatch floor** — the smallest conv is 0.017 ms and a resize
0.002 ms — so dispatch count is not the problem. The cost is concentrated in about
sixteen convolutions at ~1.17 ms each: block3 and block4's eight residual
convolutions apiece, ~151M MACs each. That is 129 GMAC/s, **0.26% of this GPU's
fp32 peak**, and ~258G texel loads per second, essentially the load-issue rate.
The kernel is bound by load *instructions*.

### What has already been tried, so you don't repeat it

| Change | Result |
| --- | --- |
| Compile-time loop bounds (`pl_shader_const`) | neutral (45.9 → 47.2 ms) |
| Weight-broadcast dispatch layout (pixel fastest) | neutral (45.9 → 48.0 ms) |
| 4x4 register tiling (0.5 loads/MAC instead of 2) | 1.26x at scale 1.0, **regression** at scale 0.5 |

The first two are kept because they cost nothing and become relevant once loads are
reduced. The tiling is kept because it wins where it matters, but it did not deliver
the 4x its load ratio implies — most likely occupancy: sixteen accumulators plus a
weight vector is a lot of registers, and at scale 0.5 quartering the thread count
leaves too few tiles to hide latency.

Untried and worth trying: per-layer tile shapes instead of a fixed 4x4, and shared
memory for the input patch.

### The honest conclusion

Even a *perfect* fp32 compute-shader kernel does not reach the 4K budget, and
1080p is not comfortably reachable either. **The tensor-core path this route
deliberately deferred is required, not optional.** That was a design assumption
before; it is now a measurement. Before sinking more time into the compute
shaders, decide between:

1. **SM 6.10 `dx::linalg`** via DXC + Agility SDK — the original design's phase 6.
   Preview API, needs an Agility redist DLL next to the exe (which conflicts with
   the single-static-binary goal), thin hardware coverage today.
2. **A smaller network** — RIFE 4.25-lite, or fewer pyramid levels, accepting
   quality loss. Cheap to evaluate: the numpy reference takes any weight blob.
3. **Restricting scope** — e.g. 1080p only, or a lower `--frame-gen-max-ratio`, and
   being explicit that 4K frame generation needs the tensor path.

### Phase 2 notes — the original DXIL plan

New module under `video/out/d3d12/fg/`. Adding files requires a `meson.build` edit,
which **works** (section 3).

- Shaders compiled to **SM 6.6 DXIL at build time** with the Windows SDK's
  `dxc.exe` (verified present: `C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\dxc.exe`,
  1.8.2502.11, plus `dxil.dll`), and the blobs embedded. No runtime compiler DLL, no
  Agility SDK, no shader-compile hitch, single static exe.
- D3D12 objects: allocator ring, one command list, a shader-visible CBV/SRV/UAV heap,
  a compute root signature, weights in a DEFAULT heap uploaded once, activations as
  **placed resources in one pre-sized heap** (no allocation during playback), and a
  timestamp query heap read **non-blockingly** (only entries past
  `GetCompletedValue()`; never `SetEventOnCompletion`).
- Interop seam is already proven by the d3d12va decode path: `pl_d3d12_get(gpu)` for
  device+queue, then `pl_d3d12_hold_ex` / `pl_d3d12_release_ex` around the work.
  **Same DIRECT queue means in-order execution, so ordering against libplacebo is
  free** — no cross-queue fences. Keep the single-queue invariant.
- Op set behind a vtable (`conv2d` + fused activation, `resize`, backward `warp`,
  `blend`, `elementwise`) so a LinAlg backend can drop in later.

### Phase 3 — the network graph

Downsample -> flow pyramid at reduced scale -> full-resolution backward warp + tiny
fusion. Then scene-cut handling: synthesize anyway and have the final blend
**select** between synth and nearest-real from a GPU-computed flag, because the CPU
cannot know the flag at record time without stalling. There is precedent for the
detector in `hdr-tonemapping.md`.

### Phase 4 — governor and tiers

Read the FG timestamp ring plus libplacebo's pass timers, EMA, compare against
`--frame-gen-budget` times the frame budget from the D3D12 sync estimator. Escalate
only at source-frame boundaries with hysteresis: raise `k` -> drop flow scale -> drop
model tier -> disable synthesis. Never stall. `p->fg_timer` and `fg_report()` already
do the non-blocking measurement half of this.

Note the project rule: reducing the *flow estimation* working scale is legitimate;
reducing output resolution or precision as a performance workaround is not.

### Phase 5 / 6

Acceptance cases per synthesizer, perfprofiling columns (`fg_us`, `fg_ratio`, `fg_k`,
`fg_synth`, `fg_repeat`, `fg_passthrough`, `fg_cut`, `fg_fallback`, `fg_tier`), docs,
and the defaults decision. Then the SM 6.10 `dx::linalg` backend behind a runtime
probe, and duplicate-frame/telecine handling.

---

## 8. Traps — each of these cost real time

**The per-vsync timestep is gated on `--interpolation`.** `draw_frame` computes
`want_temporal = opts->interpolation || frame_gen != OFF`. If that gate is ever
narrowed again, `pl_queue` reports every frame at timestamp 0, every phase is 0,
synthesis degenerates to presenting real frames — and **playback looks completely
normal**. Only the frame count distinguishes the two. That is why `fg_report()`
exists and why `check_frame_gen_active` fails a run reporting 0 synthesized frames.

**Ratio grouping must be in display time.** Quantizing the interpolation phase inside
each source frame restarts the grid at every frame boundary, putting the synthesized
image at an irregular offset — non-uniform cadence, i.e. exactly the judder the
display-locked model exists to remove. It measured 28 synth/s where a clean fraction
was expected. Hence `pl_frame_synth.vsync_index`.

**A zero-copy frame has no plane textures before `acquire`.** This caused a real
crash: `pl_render_image_prepare`'s pre-stage reuse check dereferenced
`refp->texture->params.w`. The old single-composite design made that branch
unreachable for unacquired frames; the pool made it reachable and it crashed within
seconds. The check now skips the geometry cross-check when the planes are not mapped,
which is safe because signatures are never reused across a format change.

*Residual gap, measured not assumed:* that state is rare — the "planes not mapped"
trace fires **twice in 12 s** on 4K120 content and **zero** times on the 8K gate
sample or on the light fixture. Three fixtures were tried. A `required` pattern on it
would be flaky, and a flaky assertion gets disabled and then covers nothing, so it is
deliberately not asserted. If it needs closing, the honest route is a deterministic
unit-level exercise of the reuse check, not more fixture tuning.

**`gl_FragCoord` indexing is settled, do not re-litigate it.** `dispatch.c` defines
`frag_pos(id) = vec2(id) + 0.5` and
`gl_FragCoord = vec4(frag_pos(gl_GlobalInvocationID), 0, 1)`, so
`ivec2(gl_FragCoord.xy)` is the destination texel index under an identity mapping in
both the fragment and compute paths — the compute macro exists precisely to match the
fragment convention.

**`PL_ARRAY_GROW` can move `rr->frames`.** `mix_synth` resolves endpoints to indices,
not pointers, for exactly this reason.

**Never spell a descriptor's requested name in GLSL.** `sh_desc()` rewrites it and
returns a private identifier; use what it hands back. This already caused a silently
inert shader once (see `d3d12-sync.md`).

**Every dispatch on `rr->dp` must be preceded by `pass_begin_frame()`** for the pass
that owns it. `fg_dp` is a separate dispatch specifically to stay out of this.

---

## 9. Decisions already made — do not redo the research

- **Cooperative Vectors are deprecated.** Retail SM 6.9 (Agility SDK 1.619,
  2026-02-26, DXC 1.9.2602.16) shipped Long Vectors, mandatory 16/64-bit ops,
  mandatory wave ops and DXR 1.2 — but *not* the matrix intrinsics.
- **LinAlg Matrix (SM 6.10) is the successor and is preview only** — Agility SDK
  1.720.1-preview, DXC 1.10.2605.2, shipping drivers on AMD RX 9000, NVIDIA via
  devrel, Intel planned. It also needs the Agility redist DLL, which conflicts with
  the single-static-exe requirement. Phase 6, behind a probe, not a dependency.
- **DirectML is in maintenance mode**, deprecated at Build 2025. Attractive only
  because `DirectML.dll` is inbox and it reaches tensor cores; rejected as the
  load-bearing layer. Worth one measurement as a comparison backend.
- **Windows ML / ONNX Runtime** is structurally wrong here: CPU-side session, own
  queue, per-inference CPU work, versus "no CPU thread may block".
- **libplacebo's own shader path cannot be used for the network**:
  `d3d12/gpu_pass.c` compiles `cs_5_1` DXBC via `D3DCompile`. SM 5.1 has no native
  fp16, no wave ops, no DP4a, no matrix path.
- Consequence for Blackwell: without LinAlg we cannot reach tensor cores from HLSL at
  all. "Blackwell first-class" in v1 means arch-tuned tile shapes, wave32 scheduling
  and `half2` packing — roughly an order of magnitude of the 5090's ML throughput
  stays unused, and phase 6 is what recovers it. This was accepted deliberately in
  exchange for a static single binary.

### Rejected placements (do not revisit without new information)

- Integer 2x/3x/4x of *video* fps, then tscale onto the vsync grid — reintroduces the
  blending artifacts the whole design removes.
- Frame generation in mpv on the mapped `pl_frame` planes, before libplacebo — real
  frames debanded in YUV, synthesized ones in RGB, a subtle difference alternating at
  video rate.
- After the full render at display resolution — 4x more expensive in the common
  1080p-on-4K case, and it interpolates baked-in subtitles.
- Out-of-process (VapourSynth / vs-mlrt) — CPU threads, IPC, extra copies.

---

## 10. Open questions

- ~~Actual fp16-SIMT throughput of the conv kernels on Blackwell.~~ **Measured** —
  see §7. The fp32 compute-shader kernel runs at 0.26% of peak and is load-issue
  bound; even a perfect version misses the 4K budget.
- Which of the three options in §7 to take. This is the open question that blocks
  everything else.
- Whether PQ-encoded HDR input degrades RIFE quality enough to need per-transfer
  input normalization or a separate model variant.
- Whether the inbox `DirectML.dll` on Windows 11 25H2 exposes enough of the op set to
  be a fair comparison, and how large the tensor-core gap actually is.
- Whether `--frame-gen` should ever become a shipped default. Deferred; it is gated
  by the acceptance defaults manifest, so the config file and the compiled-in
  defaults must change together.

## Last verified

2026-08-06.

- GPU forward pass validated against the numpy reference: **max |diff| 5.364e-07**
  (128x128), 9.090e-07 (512x512 scale 1.0), 1.311e-06 (512x512 scale 0.5).
- `fg_ops_create` compute self-test passes on D3D12 (RTX 5090) and on WARP.
- Full hardware functional acceptance 53/53; frame-gen cases 4/4 on hardware,
  3/3 on WARP; `meson test -C build -t 2` 264/264; `meson test fg-model` passes.

Both repos clean, committed locally, **not pushed**. The acceptance gates above
were last run before the network landed; the network is not reachable from
playback yet, so it cannot affect them — but re-run the full hardware gate once
`--frame-gen=rife` is wired.
