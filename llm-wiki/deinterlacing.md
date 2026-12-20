# Automatic D3D12 GPU deinterlacing

## Summary and selection

`--deinterlace=auto` now inserts the built-in `d3d12vpp` filter for native
D3D12VA frames. It follows decoder interlace/TFF/BFF flags, passes progressive
frames through, and produces one progressive GPU frame per field. The shipped
`etc/mpv-d3d12.conf` enables it; the compiled default remains `deinterlace=no`,
so `--no-config` runs do not deinterlace. Manual visual/performance acceptance
on real interlaced clips is still pending. Detection uses metadata; unflagged
combing and inverse telecine are not covered.

Insertion is immediate and release is hysteretic: `filters/deint_auto.c`
(`mp_deint_filter_needed()`, `MP_DEINT_AUTO_RELEASE_FRAMES = 120`) keeps an
inserted filter through short progressive runs and releases it after 120
distinct newly consumed unflagged input frames, so shot boundaries and single
misflagged frames do not drain/rebuild the chain and a genuinely progressive
stream returns to frame-rate output. Held-frame retries during asynchronous
drain or backpressure do not advance the count, and the desired recreate/release
decision is latched across the drain instead of being recomputed from the
now-NULL `p->sub.filter`. Switching from forced yes to auto preserves the
observed history: an established 120-frame run releases immediately, otherwise
release occurs after the remaining frames. Other mode changes and resets start
a fresh window and cancel stale pending decisions. `test/deinterlace-auto`
retains the pure helper tests; `test/deinterlace-state` covers the real filter
runner and subfilter drain/backpressure state machine. Upstream mpv otherwise
keeps the filter for the whole format (the old `p->sub.filter` condition); that
stickiness was the reason a single false positive locked a stream into
field-rate output.

Auto prefers a native D3D12 CUSTOM **temporal** mode with an exact supported
format/color tuple and a successful reference query. Zero-reference CUSTOM
modes are excluded by the quality policy. Otherwise it uses libplacebo GPU
BWDIF on the renderer's existing DIRECT queue. There is no automatic bob or
CPU-download fallback. Explicit `--vf=d3d12vpp=method=bwdif --deinterlace=no`
selects the shader backend for comparisons. Automatic selection honors
`--deinterlace-field-parity`; the explicit filter has its own `parity` option.

The earlier audit in `log/recent.md` describes the behavior before this
implementation: auto fell through to CPU BWDIF. That is no longer the D3D12
selection path. Other hardware and software paths retain their own selection.

## Metadata coverage and the limits of auto

Verified against this tree's FFmpeg (2026-12-19): the codec layer sets
`AV_FRAME_FLAG_INTERLACED`/`TOP_FIELD_FIRST`, not the hwaccel, and
`video/mp_image.c:1136` maps them to `MP_IMGFIELD_*`, so d3d12va frames carry
them. Setters: `h264_slice.c:1255`, `hevc/refs.c:184-187`,
`mpegvideo_dec.c:370-372` (MPEG-1/2, `!progressive_frame &&
!progressive_sequence`), `vc1dec.c:1077`, plus ProRes, DV, MJPEG, FFV1, VP5/6,
DNxHD, CFHD.

Gaps that metadata cannot close:

- Encoders that lie (1080i flagged `progressive_frame=1`) and remuxes that lose
  the flags: no decoder-level signal at all.
- `AVCodecParameters.field_order` is also populated from Matroska
  `FlagInterlaced`/`FieldOrder` (`matroskadec.c`) and `avctx->field_order` in
  the QSV decoder (`qsvdec.c`), but mpv currently maps only per-frame flags
  into `mp_image`, not `codecpar->field_order`. A stream-level hint therefore
  has no effect on the cases above. Checked and deliberately not implemented.
- Telecined film (24p in 60i) is not combed; it wants inverse telecine, which
  libplacebo does not provide. Do not deinterlace it as a substitute.
- Hybrid film/video sources need a per-shot decision; see the comb detector
  plan in `log/recent.md`.

A pixel-level comb detector was evaluated and deliberately not landed: the
readback infrastructure exists (`pl_buf_read`/`pl_tex_download` are
implemented for the D3D12 backend), but a detector that ships enabled must have
its false-positive rate validated on real grain/fine-detail content, and
`AGENTS.md` forbids automated playback runs, so it cannot be validated here.
The release hysteresis above is the part of "true auto" that can be validated
deterministically.

## Filter architecture and cadence

- `filters/f_auto_filters.c:deint_process` selects `d3d12vpp` before software
  conversion for D3D12. Mode/parity changes drain and recreate the filter.
- `video/filter/vf_d3d12vpp.c` uses `mp_refqueue`, initially one past/one future
  frame, then expands retention/lookahead to the queried native requirement.
  It verifies the decoded frame uses the renderer's actual hardware device.
- `video/filter/d3d12_deinterlace.c` owns a private libplacebo context importing
  the same device and existing DIRECT queue. It does not share the VO's mutable
  CPU dispatch/texture state. Independent plane mappings retain temporal inputs;
  repeated references to the same frame share one wrapper per subresource.
- The custom AVBufferPool creates same-format GPU output textures with render,
  UAV, and simultaneous-access flags plus per-surface fences. It preserves NV12,
  P010, and P012, including high-bit layout and quantized low bits for shader
  outputs. It does not depend on FFmpeg's narrower output-frame allocator.
- `video/filter/refqueue.c` schedules both fields as ordinary progressive mpv
  images. It halves duration, offsets the second PTS, and doubles nominal FPS.
  It no longer mutates the retained source PTS or loses the final second field
  at EOF/format drain. Tail cadence comes from packet duration, measured cadence,
  or nominal FPS. Seek/reset clears the measured cadence and temporal history.
- `video/decode/vd_lavc.c:hwdec_get_extra_frames` reserves capacity for up to
  eight past/eight future native references for fixed D3D12 pools, including
  runtime enable/manual insertion. Dynamic pools allocate as needed. Explicit
  `hwdec-extra-frames` still overrides the automatic base sizing; structural
  hints are added with checked arithmetic.
- D3D11VA reserves the bounded eight-past/eight-future requirement (16
  surfaces) up front in automatic and explicit-base modes. The decoder predates
  the filter graph and FFmpeg needs one fixed array texture for decoder output
  views, so runtime filter hints cannot safely resize it without a full reinit.
  The initial high-water hint mechanism was removed after review found that it
  could wait for 96 frames/a keyframe and drop packets. Filter insertion and
  removal now leave decoder state untouched. `vf_d3d11vpp` still rejects
  temporal modes outside the bound; mode 0 progressive passthrough, BOB and
  BLEND select zero views even when all processors exceed eight. The codec base
  is thread-aware (`17+T` for H.264/HEVC), and the existing extra-1 rule gives
  `N=32+T+max(6,V+3)+Q`. Default `T=4` needs 67 at `V=20,Q=8` and 66 at
  gpu-next `V=19,Q=8`; `--hwdec-threads=1` has `T=0` and needs 63/62. Lower
  retention can fit. Totals above 64 fail during initialization with advice to
  reduce active threads (one surface each), queue/VO retention or the fixed
  base, or to use d3d12va/d3d11va-copy. **Option A accepts the always-16
  memory/availability tradeoff intentionally:** some previously working
  non-deinterlaced configurations can now be rejected, which is user-selected
  behavior rather than an unresolved arithmetic bug.
- The real refqueue maximum is 17 images at 8 past + current + 8 future, proven
  headlessly. That test does not prove current-frame overlap or pool
  sufficiency. Overlap with the 16 reserve plus the existing extra-1 surface
  requires explicit hardware validation; the opt-in max-refs case must show no
  exhaustion, keyframe wait, or pool reallocation. A zero
  `RateConversionCapsCount` now reports `NO_CAPS` instead of processor-0
  fallback.

25 interlaced frames/s become 50 progressive frames/s; 30000/1001 become
60000/1001. The VO, PRE/POST cache, interpolation, and VRR see this ordinary
progressive stream. They do not acquire concurrent interlaced fields through
the VO's shared base-layer mapper, so this implementation does not depend on
adding `first_field` metadata to `vo_gpu_next`.

## Native processing and capability policy

`video/filter/d3d12_vpp.c` queries exact input/output support and
`D3D12_FEATURE_VIDEO_PROCESS_REFERENCE_INFO` for CUSTOM. It caches TFF/BFF
processors, rejects requirements above eight frames in either direction, and
uses BWDIF when references are incomplete at stream boundaries. Unsupported
DXGI color tuples also use BWDIF instead of substituting a different matrix,
range, or chroma location. The native backend has a VIDEO_PROCESS queue on the
same device; graphics, compute, and shader transfers retain one DIRECT queue.

Native processing uses `ProcessFrames1` with explicit field type, cyclic
output indices 0/1, sequential input field indices, and discontinuity/repeat
flags. Command allocators and submitted resources survive until actual fence
completion. A bounded command pool waits on a completion event only when every
slot remains in flight; there are no polling delays or timing assumptions.

The local hardware advertised CUSTOM but reported zero past/future references.
An offscreen readback investigation showed it honors TFF/BFF for the first
output but returns that first field again at output index 1. Explicit per-call
field type, input-field numbering, repeat flags, and alternate rate conventions
did not resolve it. Auto excludes this zero-reference mode and passes pixel
checks using GPU BWDIF. This is a capability/quality policy, not a vendor-name
blacklist. Native CUSTOM on hardware reporting a temporal mode remains
unverified locally; the hardware readback test will exercise it when eligible.

Microsoft's [deinterlacing flags](https://learn.microsoft.com/en-us/windows/win32/api/d3d12video/ne-d3d12video-d3d12_video_process_deinterlace_flags)
require the queried references for CUSTOM and allow bob degradation when they
are missing. [Input stream rate semantics](https://learn.microsoft.com/en-us/windows/win32/api/d3d12video/ns-d3d12video-d3d12_video_process_input_stream_rate)
describe both field indices; [ProcessFrames1](https://learn.microsoft.com/en-us/windows/win32/api/d3d12video/nf-d3d12video-id3d12videoprocesscommandlist1-processframes1)
supports per-call field type. Capability bits alone do not establish quality.

`build-release.py:patch_ffmpeg_d3d12_reference_query` repairs the maintained
FFmpeg Meson shim with a real SDK compile probe **before** `tmpconfig.h` freezes
`conf`. The generated build now has
`CONFIG_D3D12_VIDEO_PROCESS_REFERENCE_INFO=1`. The patch is idempotent; vendored
FFmpeg edits remain generated/uncommitted. FFmpeg's separate manual
`deinterlace_d3d12` filter still has its own mode defaults and bob fallback;
it is not the automatic filter implemented here.

## Synchronization and ownership invariants

The native filter, shader filter, and VO mapper protect per-surface fence-value
reads/submissions/publication with the same recursive AVHWDeviceContext lock.
GPU work stays asynchronous. Native submissions wait on every input/output
surface fence, transition the actual planes/array slices, and signal their new
values after processing. Repeated resource/slice references receive one state
transition. Submitted resources and fences retain COM references until retired.

`video/out/d3d12/hwdec_d3d12va.c` exports the borrowed DIRECT queue through
`mp_hwdec_ctx` and records each mapper's acquired fence value. A renderer may
acquire a progressive surface that subsequently serves as a temporal reference
on VIDEO_PROCESS. Before releasing it, the renderer joins any newer published
reader value before signaling a larger DIRECT value. A mutex alone is
insufficient: without that GPU wait, the larger value could overtake the native
reader and permit the decoder to reuse a surface too early.

Shader work uses separate mappings for current/past/future and output on the
same DIRECT queue; each plane is returned to COMMON, with one completion signal
covering the frame. GPU submission failures fail the filter with diagnostics
rather than silently switching to a CPU path. Native CUSTOM selection,
reference requirements, boundary fallback, shader selection, and per-backend
field totals are logged without per-frame informational noise.

## Diagnostics and validation

Useful verbose lines include `D3D12 CUSTOM ... has no temporal references`,
`native CUSTOM`, `GPU BWDIF`, and `D3D12 deinterlace totals`. For runtime
investigation use `--msg-level=all=debug --log-file=...`. A
`HW-downloading from d3d12` line is a zero-copy failure. The
`deinterlace-active` property alone does not prove GPU work or output cadence.

Focused coverage:

- `test/deinterlace_queue.c` runs the real filter runner/refqueue, stubbing only
  conversion and unrelated services. It covers TFF/BFF, forced parity, field
  timestamps/durations, unchanged temporal-source PTS, EOF including one-frame
  clips, mixed progressive/format drains, and reset with a new cadence.
- `test/deinterlace_state.c` drives the actual auto filter and `mp_subfilter`
  implementation with a controllable inserted filter and output
  disconnect/reconnect. It covers below-threshold mode/parity drains, 119/120
  release, distinct-frame counting during EOF delay and output backpressure,
  reset during/outside
  drain, and flagged re-entry. `test/deinterlace_auto.c` remains the pure
  helper test and is not a substitute for this state-machine coverage.
- `test/d3d11vpp_caps.c` exercises the production processor selector: mode 0
  succeeds with zero past/future views when every processor exceeds eight,
  while temporal modes retain the bound and fallback errors. `test/hwdec_pool.c`
  uses release-active `mp_require` assertions and covers active-thread counts
  0/1/2/3/4/8, the true 64 boundaries, explicit-base reserve and overflow
  rejection. `test/deinterlace_queue.c` proves the real 17-frame maximum hold at
  8/8. `test/test_decoder_pool_source.py` proves the runtime filter-hint/reinit
  path stays absent while genuine `VDCTRL_REINIT` and seek keyframe waits remain.
  `test/test_d3d11va_pool.py` checks the integrated allocation/rejection parser
  and derived active-thread boundary headlessly; the real H.264 toggle, heavy
  budget, and max-ref cases are opt-in and remain unrun.
- `test/gpu_deinterlace.c` uses offscreen GPU surfaces, separate producer and
  renderer contexts on one DIRECT queue, and test-only upload/readback. WARP
  covers NV12/P010/P012 primary-field samples, cubic spatial interpolation,
  static temporal detail, high-bit layout, both field orders, reset, repeated
  references, and batches with work in flight. `--hardware` covers NV12/P010
  auto and forced BWDIF and supplies the actual native reference count when
  eligible. D3D12 errors/corruption fail the test.
- `TOOLS/d3d12-acceptance.py:deinterlace_cases` adds six user-run extended
  hardware cases at swapchain depth 2. A generated 25 fps GPU-decodable fixture
  gets metadata-only TFF/BFF/progressive marking; Lua checks progressive D3D12
  output, 50/25 fps, automatic-filter state, and exact-seek/flush. The new
  `deinterlace-auto-release-state` and `deinterlace-parity-mode-state` cases
  drive runtime mode/parity changes and require recreation below threshold,
  release at 120, and flagged re-entry in the production log. These fixtures
  do not establish visual deinterlacing quality. Static checks prohibit frame
  downloads, copy substitution, and native bob in the new backends.
- `TOOLS/d3d12-acceptance.py --d3d11va-pool-check=basic|max-refs|all` adds
  opt-in real H.264 D3D11VA cases. Basic checks default-4 codec base 21, one
  allocation across insert/remove toggles, and a separate heavy-budget
  allocation-or-fail-loud record. Max-refs requires a driver exposing 8/8 and
  checks the real 17-frame hold without exhaustion, keyframe waits, or pool
  reallocation. These integrated cases were added but not run; a heavy-case
  rejection confirms option A's accepted fail-loud behavior, not playback
  success. See `DOCS/d3d12.md` for commands.

Manual playback/visual quality and the audio/stats zero-drop/vo-delayed/mistimed
plus GPU P95 <80% field-budget gate remain pending, including depth 2. Filter
GPU work precedes the VO and must be included in total GPU profiling. No agent
playback, benchmarks, or acceptance runs were launched. See `DOCS/d3d12.md`
and `DOCS/man/vf.rst` for commands and filter options.

## Last verified / stale risk

2026-12-20: option A is finalized after the Batch B second independent re-review.
`vd_lavc.c` and `refqueue.c` passed recorded-flag clang-cl `/Zs` checks.
`deinterlace-queue` linked and exited 0 in normal and NDEBUG builds, including
the real 17-frame maximum-hold case; `hwdec-pool` and `d3d11vpp-caps` also
exited 0 in both modes. Python passed three decoder-source tests, seven
D3D11VA log-parser tests, one documented-defaults test and four
acceptance-default tests (one explicit binary skip without `MPV_BINARY`; all
four passed with an older main-checkout binary that does not contain this
revision). Python compilation and `git diff --check` passed. No full build,
Meson test, mpv playback or acceptance run was performed. Integrated
compilation/Meson execution, a new-binary `--list-options` smoke run, the
opt-in H.264 pool/toggle/heavy/max-ref cases, and hardware acceptance remain
required. Option A's always-16 availability tradeoff is accepted; only the
17-versus-16 overlap remains a hardware-proof gate. There is no runtime
fixed-pool reinit path left to validate.
The 2026-10-30 build/readback results below predate Batch B and are not
evidence for these changes: incremental mpv.exe/mpv.com build and focused
queue/GPU tests; WARP NV12/P010/P012 and physical-GPU NV12/P010
auto/forced-BWDIF readback. Final readback covered 50 fields per WARP format
and 34 per hardware mode/format, including repeated references. The eligible
temporal-native branch still needs hardware validation on another capability
set. Recheck SDK probes, FFmpeg surface layout/locking, libplacebo interop
contracts, and output cadence after dependency/upstream changes.
