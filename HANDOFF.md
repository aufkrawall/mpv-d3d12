# Frame generation — hand-off

Written 2026-08-06. Standalone hand-off: everything needed to resume this work in a
fresh session. `llm-wiki/frame-generation.md` holds the longer design rationale and
decision record — this document is the "where we are, what to do next, and what will
waste your time" side, and is self-contained enough to work from without it.

**One-line state:** the synthesis seam, the pacing model, the diagnostics and the
test infrastructure are implemented and fully gated, and the model tooling plus a
validated numpy reference of the network exist. What is missing is the GPU
implementation — the only synthesizer wired into mpv today is a linear blend,
which creates no new motion.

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
| mpv | `cae5cfe475` | IFNet graph — compiles, **not yet validated** |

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

**The op set is complete and every op is validated on both D3D12 (RTX 5090) and
WARP.** `video/out/fg/`:

| Op | Notes |
| --- | --- |
| `fg_tensor_alloc` / `fg_tensor_free` | r32f texel buffers, NHWC, channel-fastest |
| `fg_fill_channels`, `fg_copy_channels` | strided channel ranges |
| `fg_conv2d` / `fg_conv2d_raw` | stride/pad, ResConv beta residual, LeakyReLU |
| `fg_conv_transpose2d` | 4x4 s2 p1, pixel shuffle folded into the write |
| `fg_resize` | bilinear, **align_corners=false**, with a value multiplier |
| `fg_warp` | backward warp, **align_corners=true** + border |
| `fg_add` | elementwise |

`fg_ops_create` runs a self-test and **refuses to start if it fails**, because the
shaders go GLSL → SPIR-V → HLSL → DXBC here and a mistranslated buffer access
would otherwise surface as a subtly wrong picture. Each op is checked against an
independent implementation — the transposed conv against a *scatter*-form
reference (the shader is a gather, so they agree only if both are right), the warp
against an exact integer shift including the border clamp, resize against an exact
2x upscale. **It has caught four real bugs so far. Extend it with every new op.**

Two conventions that are easy to get wrong and that the reference depends on:
`resize` is align_corners=false (`F.interpolate` default), `warp` is
align_corners=true (`grid_sample`). Mixing them shifts the image by a fraction of
a pixel — visible as soft doubling on fine detail. Also, the warp's normalized-grid
round trip cancels exactly, so it reduces to `ix = x + flow.x`.

`net.c` is **written and compiling but completely unvalidated** — nothing calls
`fg_net_run` yet and its output has never been compared to the reference. It
assembles the Head encoder, the five blocks with flow accumulation and warping,
and the sigmoid-mask merge, following `TOOLS/fg/ifnet.py`. It already handles the
input padding and builds each block's input directly at that block's working
resolution, so the full-size concatenation never exists (exact, because bilinear
resizing commutes with concatenation, and necessary because a 28-channel 4K
tensor would need 232M texels against a 134M cap).

**Next steps, in order:**

1. **Validate `fg_net_run` against `TOOLS/fg-reference.py` on identical input.**
   Do this before anything else and before trusting a single pixel. The cheapest
   route is a debug path that uploads a fixed test image pair, runs the graph,
   reads the result back and compares — the self-test already does exactly this
   shape of thing for the individual ops. Expect the first run to be wrong
   somewhere; the reference is what localises it.
2. The colour entry/exit: PRE composites arrive in the source `repr` (usually
   YUV) and the source transfer, so decode to RGB [0,1] on the way in using the
   recorded matrix, and re-encode on the way out.
3. Wire as `--frame-gen=rife` alongside `blend`, keeping `blend` as the A/B
   baseline.
4. Only then optimise. The convolution is one thread per output element with
   uniform loop bounds — nothing unrolls, nothing is staged in shared memory.
   Expect it to be far too slow at first; that is deliberate, and the numpy
   reference plus the self-test are what make a tiled rewrite safe.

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

## 7. Traps — each of these cost real time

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

## 8. Decisions already made — do not redo the research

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

## 9. Open questions

- Actual fp16-SIMT throughput of the conv kernels on Blackwell. The whole ratio/tier
  table depends on it, and it is still unmeasured. Phase 2 must produce it early.
- Whether PQ-encoded HDR input degrades RIFE quality enough to need per-transfer
  input normalization or a separate model variant.
- Whether the inbox `DirectML.dll` on Windows 11 25H2 exposes enough of the op set to
  be a fair comparison, and how large the tensor-core gap actually is.
- Whether `--frame-gen` should ever become a shipped default. Deferred; it is gated
  by the acceptance defaults manifest, so the config file and the compiled-in
  defaults must change together.

## Last verified

2026-08-06. Full hardware functional acceptance 53/53, `meson test` 264/264,
frame-gen cases 4/4 on hardware. Both repos clean, committed locally, not pushed.
