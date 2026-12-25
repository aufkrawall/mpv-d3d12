# Zero-copy d3d11va interop for the D3D12 renderer

Last verified: 2026-12-20 (capability-derived D3D11VA temporal reserve after an
8K allocation regression; focused C/Python tests, incremental build, and a
standalone 30-frame 8K decode/software-hash comparison passed). The 2026-12-19
RTX 5070 build and playback results below predate Batch B: hardware decoding was
confirmed, a pixel-identical screenshot matched the previous build, and the
per-texture handle cache was active. Real mpv 8K playback with the new reserve
is user-confirmed; long-run validation and the maximum-reference current-frame
overlap remain hardware-proof gates. A multi-texture chunking prototype was
rejected after global DXVA indices crashed the driver and local indices produced
7/30 incorrect frames against software hashes; it was fully reverted and is not
part of the fix.

## Summary

`--hwdec=d3d11va` on `--vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12` decodes
on a native D3D11 device and renders the decode surfaces directly on the D3D12
device: no CPU download, no GPU copy. D3D11On12 cannot do this (its video
interfaces return E_NOTIMPL), so the interop is shared textures + shared fences
across two devices on the same adapter.

## Architecture

- `video/out/d3d12/hwdec_d3d11va.c` - the interop driver (registered as
  `ra_hwdec_d3d11va_d3d12`, name "d3d11va", gated on `HAVE_D3D11VA_D3D12`).
  init: LUID-match the renderer adapter (`pl_d3d12->adapter_luid` via
  `mp_get_dxgi_adapter_by_luid`), create a D3D11 device with
  `D3D11_CREATE_DEVICE_VIDEO_SUPPORT`, create two shared D3D12 fences
  (decode + render) and pass their NT handles to FFmpeg through
  `AVD3D11VADeviceContext.sync_*_fence_handle` before `av_hwdevice_ctx_init`.
  Probe sharing with `probe_share_format`, which covers CreateTexture2D,
  shared-handle acquisition, and D3D12 OpenSharedHandle for the actual format
  and bind flags. Init scores NV12/P010 decoder (`DECODER`, two slices) and
  filter-output (`RTV|SRV`, one slice) probes, preferring the most decode
  formats, then output formats, retaining `SHARED|NTHANDLE` on a tie and using
  plain `SHARED` otherwise. Each mapper also probes its actual surface format
  and bind flags once on first use; failures are latched and rate-limited with
  stage/HRESULT and copy-path advice. Every probe is only 64x64 with one or two
  slices: production-size 8K/30-slice allocation failures, DecoderBeginFrame and
  real codec submission are explicit residuals, not covered claims. Probe/map
  failure remains fatal and actionable; no automatic copy fallback is added.
  Refuses WARP and adapter mismatch (log line, copy fallback kept).
- map: read `AVD3D11FrameDescriptor.sync_decode_value` (via
  `mapper->src->bufs[0]->data`, validated against planes[0]/planes[1]), get
  the surface's opened resource from the per-texture/resource cache
  (`cache_open`; NT handle via `IDXGIResource1::CreateSharedHandle`, legacy
  `IDXGIResource::GetSharedHandle` as fallback with its HRESULT checked), wrap
  each plane with
  `pl_d3d12_wrap` (array_slice = pool index, plane_slice = plane),
  `pl_d3d12_release_ex` waits the decode fence on plane 0.
- cache: `struct cached_surface` holds, per **texture** (not per array slice:
  one DXGI handle covers the whole resource and a fixed pool is one texture
  array), an owning reference to the D3D11 texture, its frames context and the
  opened `ID3D12Resource`. Keying on `(texture, slice)` re-opened a multi-
  gigabyte 8K pool array once per surface and exhausted the D3D12 device with
  `E_OUTOFMEMORY`. Opening a shared handle is ~200 us of synchronous driver
  time on NVIDIA (measured, resolution independent, does not block on GPU
  work), so opening per map would cost ~0.2-0.4 ms of render-thread time per
  frame. Because the cached texture is AddRef'd, pointer identity is a safe
  key and a stale entry can never alias a new surface; entries are dropped when
  a different frames context appears (`av_buffer_ref` of `mp_image->hwctx`),
  when the last mapper is freed, and at uninit. gpu-next frees its mappers once
  the VO is configured for software frames; before 2026-12-23 it kept them, so
  the decode pool of the last hardware decoded file (about 2 GB at 8K) stayed
  allocated for as long as the window existed. `av_buffer_ref` is checked before taking cache references; OOM
  returns the original opened resource through the uncached path instead of
  appending a NULL frames context. Persistent cache-open errors are
  rate-limited to 1/s with a total, and `handle_opens` increments only after a
  successful D3D12 open. `--msg-level=all=v` reports opens, cached resources,
  and cache errors at teardown; the pre-Batch-B 600-frame run showed 5/5 and a
  two-file run 10/5.
- unmap: `pl_d3d12_hold_ex` signals the render fence (ordered after the
  frame's sampling), publishes `desc->sync_render_value`, and parks the opened
  resource in a pending list retired once the render fence passes (the opened
  ID3D12Resource must outlive the in-flight GPU work; no cache, so frames
  context recreations cannot go stale).
- All descriptor value access happens under FFmpeg's device lock
  (`device_hwctx->lock`), which also serializes decoder submissions
  (`ff_dxva2_lock` uses the same lock for AV_PIX_FMT_D3D11). `vf_d3d11vpp`
  holds `device_hwctx->lock` continuously across `Wait(sync_render_fence)`,
  `VideoProcessorSetStreamFrameFormat`, `VideoProcessorBlt`, and
  `Signal(sync_decode_fence)` (checking both `Wait` and `Signal` HRESULTs
  before publishing `sync_decode_value`). `dxva2.c` likewise checks `Wait` and
  `Signal` HRESULTs before publishing `desc->sync_decode_value`. `uninit()`
  drains `pl_gpu_finish()` before releasing pending shared resources and
  fences. The mapper reads `ID3D11Fence_GetCompletedValue`
  once for its decode-behind condition and log, and emits the same
  `PP_EVENT_DECODE_BEHIND` / frame decode-deficit profiling records as D3D12VA.

## FFmpeg external-sync patch (build-release.py)

`prepare_ffmpeg_d3d11va_sync()` applies three anchored patches (idempotent,
drift-rejecting, tested in `test/test_ffmpeg_patches.py`):

- `libavutil/hwcontext_d3d11va.h`: appends `sync_decode_value`/
  `sync_render_value` to `AVD3D11FrameDescriptor` and the sync handle/fence/
  context/counter fields to `AVD3D11VADeviceContext` (forward-declares
  `ID3D11Fence`/`ID3D11DeviceContext4`). The doc comment states the contracts:
  decode-submission-only signaling, fence liveness (no timeouts), VLD
  exclusion, and the transfer_data rules.
- `libavutil/hwcontext_d3d11va.c`: device_init opens both handles with
  `ID3D11Device5::OpenSharedFence` + queries `ID3D11DeviceContext4`;
  device_uninit releases them. Includes `<d3d11_3.h>`/`<d3d11_4.h>`.
  `d3d11va_transfer_data` waits on the surface's `sync_decode_value` before a
  CPU download (the wait is inserted into the immediate context stream before
  the copy, so the Map that follows is ordered after the decode) and refuses
  CPU uploads with `AVERROR(EINVAL)` while external sync is active (the
  decoder does not join that transfer path; a CPU write would race in-flight
  decode work).
- `libavcodec/dxva2.c` (`ff_dxva2_common_end_frame`): before
  `DecoderBeginFrame`, `ID3D11DeviceContext4::Wait(render_fence,
  desc->sync_render_value)`; after `DecoderEndFrame`, `Signal(decode_fence,
  ++sync_counter)` and publish `desc->sync_decode_value` - but only when
  `!result && SUCCEEDED(hr)`, i.e. the frame's buffers were all submitted and
  DecoderEndFrame succeeded. A failed submission publishes no new value; the
  renderer treats a missing value as "not decoded". Guarded on
  `avctx->pix_fmt == AV_PIX_FMT_D3D11`; inactive unless both handles were set.

Both fences are created on the D3D12 side (`ID3D12Device::CreateFence` +
`D3D12_FENCE_FLAG_SHARED` + `CreateSharedHandle`) because handle extraction is
only certain there; FFmpeg only ever opens them. Signaling from the D3D11
immediate context on a D3D12-created fence is the documented interop pattern.

**Contracts (documented in the patched header):**

- **Decode-submission-only:** the decode fence is signaled only after a
  fully successful submission. No arbitrary timeouts exist anywhere in the
  protocol - a fence that never signals stalls the pipeline, which is an API
  user contract violation, not a condition the decoder papers over.
- **Fence liveness:** the API user must keep both fences alive until
  `av_hwdevice_ctx_free()`.
- **VLD exclusion:** the legacy `AV_PIX_FMT_D3D11VA_VLD` path has no
  hw_frames_ctx/frame descriptor to publish or consume fence values through.
  External sync is not supported for VLD; setting the handles and decoding
  via VLD leaves the fences unused (no synchronization happens).
- **Missing patch sources fail loudly:** when an FFmpeg checkout exists but
  a required patch source file is missing, `prepare_ffmpeg_d3d11va_sync()`
  raises instead of silently skipping. `check_ffmpeg_revision_current()`
  recovers clean strict-fast-forward checkouts and refuses dirty or diverged
  ones after an allowed `FFMPEG_REVISION` bump.

`video/filter/vf_d3d11vpp.c` participates under `#if HAVE_D3D11VA_D3D12`:
waits on `sync_render_value` before its `VideoProcessorBlt` overwrites a pooled
output surface and signals/publishes `sync_decode_value` after it, so
`--deinterlace=auto` hardware deinterlacing of d3d11va frames stays zero-copy
(the auto filter inserter in `filters/f_auto_filters.c` picks `d3d11vpp` for
IMGFMT_D3D11 input, and it now finds this device on the D3D12 VO).

Batch B and its independent-review revision bound accepted temporal processor
modes to eight past/eight future references, preferring a matching mode within
that limit and failing with an actionable error when none exists instead of
truncating the selected mode's references. The decoder is created before the
filter graph, so a runtime actual-count hint cannot safely resize FFmpeg's fixed
array texture without a full reinit; the initial hint implementation was removed.
Fixed pools now query progressive/TFF/BFF processor capabilities at the actual
frame size and reserve the maximum selected by the same mode selector across
passthrough, BOB, BLEND, adaptive, motion compensation, and IVTC. The static
16-surface bound is only the query-failure fallback. Filter insertion/removal
causes no decoder reinit, keyframe wait or packet drop, and each later selection
is checked against the reserve recorded in `AVHWFramesContext.user_opaque`.
Progressive passthrough (mode 0), BOB and BLEND return zero past/future views
even when all processors advertise excessive references. FFmpeg also adds active
frame threads to the codec base.

## Driver compatibility (historical measurements on NVIDIA GeForce RTX 5070, driver 621.47)

The whole problem is which `MiscFlags` a driver accepts for *decoder* surfaces.
A standalone matrix (temp/texflags-matrix.c, temp/share-cost.c,
temp/blocking-test.c) on a 4K NV12 `DEC|SRV` array-8 texture:

| MiscFlags | CreateTexture2D | Handle | D3D12 open | DecoderBeginFrame |
|---|---|---|---|---|
| `SHARED` | ok | legacy only | ok | ok |
| `SHARED\|NTHANDLE` (0x802) | ok | **NT** | ok | **ok** |
| `NTHANDLE` (0x800) | **E_INVALIDARG** | - | - | - |
| `NTHANDLE\|KEYEDMUTEX` (0x900) | ok | NT | ok | **E_INVALIDARG** |
| `KEYEDMUTEX` | ok | legacy only | ok | ok |
| `SHARED\|KEYEDMUTEX` | **E_INVALIDARG** | - | - | - |

This table records the earlier standalone driver experiments, including real
DecoderBeginFrame calls. The newer in-tree `probe_share_format` checks only
creation, handle acquisition, and D3D12 open; it does not inherit that
DecoderBeginFrame coverage.

- `NTHANDLE` alone is rejected for *every* format and bind, including plain
  `B8G8R8A8` `SRV|RTV` render targets and a device created without
  `D3D11_CREATE_DEVICE_VIDEO_SUPPORT`. It is the flag combination, not the
  video formats, that the driver refuses.
- `NTHANDLE|KEYEDMUTEX` gets a texture and an NT handle, and even
  `CreateVideoDecoderOutputView` succeeds, but the first real decode fails:
  `Failed to begin frame: 0x80070057`. So NT handles alone are unusable for
  decode on this driver - this is the real reason the legacy path was picked,
  not "NVIDIA rejects NTHANDLE for every combination" as an earlier note said.
- `SHARED|NTHANDLE` decodes and yields a real NT handle, so the interop
  prefers it and falls back to plain `SHARED` when a driver rejects the
  combination at creation time (the same failure the decoder would hit).
- Once opened, D3D12 reports the resource with `ALLOW_SIMULTANEOUS_ACCESS`
  (0x20) and no `DENY_SHADER_RESOURCE`, so plane SRVs create cleanly. Measured
  on a real 8K AV1 10-bit decode surface (not a probe texture): D3D12 still
  tracks and validates this resource's state like any other (a copy from it in
  a shader-read state is rejected with "Missing State: COPY_SOURCE"), so
  `pl_d3d12_transition_tex`'s barriers on wrapped textures are legitimate and
  must not be skipped; the mapper's own `release_ex`/`hold_ex` keep it in
  `COMMON` at the interop boundary.
- Decode surfaces are **padded**: FFmpeg allocates `avcodec_align_dimensions2`
  rows, so 8K video (7680x4320) decodes into a 7680x**4352** P010 array and the
  chroma plane is 3840x**2176**. The mapper must wrap the *texture* dimensions
  (as it does), because mpv hands libplacebo the video rect in pixels through
  `pl_frame.crop` and that rect is normalised against the declared texture
  size - declaring the video size instead would stretch the image and sample
  the padding. D3D12VA surfaces are not padded (FFmpeg creates them at the
  frame size), which is why this only shows up on the d3d11va path.
- Handle cost (`OpenSharedHandle`): ~180-290 us per call, invariant to
  resolution, identical for NT and legacy handles, and unrelated to GPU load
  (294 us idle vs 288 us with a saturated copy queue). It is CPU-side driver
  time, hence the cache; a cached lookup costs 0.48 us.
- The two shared fences (created on D3D12, opened on D3D11 via
  `OpenSharedFence`) work unchanged; they are separate objects from the
  texture sharing and always use NT handles.

## Invariants and failure modes

- Same adapter (LUID) is mandatory for the shared handles; mismatch or WARP
  disables the interop with a log line and keeps the copy fallback.
- A frame with `sync_decode_value == 0` (not produced by the synced decoder or
  vpp path) is refused by the mapper (rate-limited error) rather than sampled
  unsynchronized.
- The decoder can only reuse a surface after all pool refs drop, so a
  descriptor's `sync_decode_value` cannot be overwritten while mpv holds the
  frame - the map-time wait is exact, not conservative.
- Fixed pools must count every frame the pipeline can hold, or the pool runs
  dry and FFmpeg fails the decode with "Static surface pool size exceeded"
  (fatal; a few of them trip `--hwdec-software-fallback` and the file stays on
  software). `hwdec_get_extra_frames()` covers codec + `vo_get_num_frame_refs()`
  + inflight, the decoder queue's full `max_samples` reservation (clamped to one
  real frame at zero, without reduction by duration/bytes), and the temporal
  reserve `R` derived from actual processor capabilities. Queue existence, not
  a runtime `use_queue` check, is authoritative. Additions are checked so extreme
  values fail loudly instead of wrapping negative or shrinking a pool. Native
  D3D11VA uses `R` in automatic and explicit-base modes and falls back to 16 if
  any progressive/TFF/BFF query fails; requests above 64 are rejected during
  initialization with reduction advice. The H.264/HEVC codec base is `17+T`.
  With `V` VO refs and queue `Q`, the existing extra-1 rule gives
  `N=16+T+max(6,V+3)+R+Q` and boundary `T<=48-max(6,V+3)-R-Q`. The static
  `R=16` examples remain in `test/hwdec_pool.c`. On the RTX 5070 at 8K, `R=3`
  from 2 past + 1 future; the shipped AV1 case (`B=9,V=11,Q=8`) needs 33 rather
  than 46 surfaces. Existing D3D12VA automatic/explicit behavior is unchanged.
- **Runtime reserve enforcement:** the selected reserve is recorded with a
  magic-tagged `mp_hwdec_pool_info` in `AVHWFramesContext.user_opaque` and is
  part of cached-pool equivalence. `vf_d3d11vpp` computes the selected mode's
  past + max(future,1) requirement and fails actionably if it exceeds the
  recorded reserve. This covers runtime mode/scale/capability changes without
  silently exhausting the fixed pool; query failure retains the conservative
  static bound. Reference caps and deinterlace quality are not reduced.
- FFmpeg's D3D11VA decoder creates one output view per array slice of
  `AVD3D11VAFramesContext.texture`. With `initial_pool_size=0`, its pool instead
  allocates independent single textures and leaves that texture unset, so
  dynamic individual textures are not a decode-valid resize/fallback strategy.
  This is why the review revision uses an upfront bounded reservation rather
  than runtime pool reinit or a dynamic-pool switch.
- `vf_d3d11vpp` accepts temporal modes only within eight past/eight future,
  preferring a matching mode within the bound and failing actionably otherwise.
  Mode 0 progressive passthrough, BOB and BLEND produce zero past/future views
  even if every processor exceeds eight. There is no filter-to-decoder callback,
  dirty hint, idle-wakeup path or unlocked `track->dec` read left to maintain;
  removing that mechanism also removed those review residuals. A zero
  `RateConversionCapsCount` now reports `NO_CAPS` instead of using processor 0.
- **Current-frame overlap requires hardware proof:** the real refqueue reaches
  17 held images at 8 past + current + 8 future and 4 at the 8K driver's 2/1
  capability, proven by `test/deinterlace_queue.c` for the former. That unit
  test does not prove current-frame overlap or pool sufficiency. The opt-in
  `d3d11va-h264-max-refs` integrated case must show the 17-frame hold without
  `Static surface pool size exceeded`, keyframe waits, or pool reallocation;
  the 8K 4-versus-3 case needs equivalent proof. Until then, overlap at maximum
  simultaneous decoder/VO/queue/filter retention remains unverified.
- `video/out/gpu/hwdec.c` loads ALL same-named drivers for an explicit
  `--hwdec-interop=` name (two drivers share the name "d3d11va"; each init
  self-selects by RA).
- `filters/f_auto_filters.c` probe order lists `d3d12va` before `d3d11va`
  (vd_lavc.c `hwdec_autoprobe_info`) so `--hwdec=auto` keeps preferring
  D3D12VA on the D3D12 renderer now that both initialize.
- Meson feature `d3d11va-d3d12` = d3d12 + d3d-hwaccel +
  `cc.has_member(AVD3D11VADeviceContext, sync_decode_fence_handle)`; without
  the patched FFmpeg headers the driver is not compiled and everything falls
  back to the copy path.
- Interlaced MPEG-2 content needs `--hwdec-codecs=all` (or an explicit codec
  entry) in addition to `--hwdec=d3d11va`: `mpeg2video` is not on mpv's hwdec
  whitelist, so without it mpv logs "not on whitelist" and software-decodes
  while `vf_d3d11vpp` silently never runs. Any earlier note claiming plain
  `--deinterlace=auto` proves the d3d11vpp zero-copy path is incomplete.

## Verification state

- **Capability-reserve validation (2026-12-20):** affected objects and the
  incremental player/test build passed. `d3d11vpp-caps` and `hwdec-pool` exited
  0; Python passed 8/8 pool-log tests and 4/4 decoder-source tests. Standalone
  allocation probes passed at 30 and 33 surfaces and failed at 46 with
  `E_OUTOFMEMORY`; the 8K capability query reported 2 past + 1 future for all
  three frame formats. A real single-array 33-surface AV1 decode held 30 frames
  and matched independent software luma/chroma hashes on all 30. The rejected
  multi-texture prototype produced 7/30 mismatches and was fully reverted.
  All 407/407 Meson tests passed, including the new-binary acceptance-defaults
  smoke test. Real mpv 8K playback with the integrated reserve is user-confirmed.
  Opt-in H.264 toggle/max-ref cases and current-frame overlap proof remain
  pending. No matched d3d11va-versus-d3d12va performance benchmark exists on
  this build, so efficiency parity is not claimed. Everything below is
  historical evidence, not validation of the new reserve.
- **Runtime verified** (2026-12-19, real user session, RTX 5070 / driver 621.47):
  interlaced MPEG-2 decodes with `Using hardware decoding (d3d11va)` on the
  D3D12 renderer, `d3d11[nv12]` frames reach the VO, and
  `--deinterlace=auto` engages `d3d11vpp` with no mapper refusals.
- **Pixel regression check** for the `SHARED|NTHANDLE` + cache change: a frame
  captured through the real D3D12 renderer at a fixed playback time
  (temp/shot.lua, `screenshot-to-file`) is byte-identical to the same frame
  from the previous legacy-handle build (md5 7dc836d0904c2acc277013d0fa170b37).
- **Cache verified**: 600 frames -> "5 shared-handle opens for 5 cached
  surfaces" (previously 1200 opens for the same run); a two-file playlist ->
  10 opens / 5 cached, proving the frames-context flush path.
- `--gpu-debug=yes` run clean (no D3D12 validation messages); `--hwdec=auto`
  still prefers `d3d12va`.
- **Read path verified at 8K** (2026-12-19, `temp/d3d11va-view-probe.c`): decode
  the user's 8K AV1 10-bit HDR file with libavcodec + d3d11va under the
  interop's exact surface flags (`SHARED|NTHANDLE`, `DEC|SRV`, pool of 20), open
  every surface on D3D12 like the mapper does, and compare the D3D12 view of
  the array-slice subresource plane-by-plane against a D3D11 staging readback:
  luma and chroma hashes match on every frame and every pool slice. So the
  shared-handle data path itself does not corrupt content.
- **Fence protocol verified** (`temp/fence-semantics.c`): a D3D11
  immediate-context `Signal` after queued GPU work is only observed by a D3D12
  fence poll *after* that work completes, and a queued D3D11 `Wait` for a
  D3D12-signaled value blocks the D3D11 stream behind the render work. Both
  directions of the interop's synchronization are therefore real, not
  CPU-immediate.
- **Resolved** (2026-12-19, user log): the purple flashes were not the video
  path at all. `OpenSharedHandle` began returning `E_OUTOFMEMORY` 0.6 s into
  8K playback because the open cache was keyed per array slice (453 opens for
  7 cached surfaces), so every map failed, `pl_render_image_mix` failed with
  it, and `draw_frame` cleared the swapchain to the purple error colour
  (`vo_gpu_next.c` "clear with purple to indicate error") - the entire window,
  OSD included, flickering. Fixed by keying the cache per texture.
- Earlier note (superseded): the user reported intermittent purple/chroma flashes
  with `--hwdec=d3d11va` at 8K AV1 10-bit HDR that do not appear with
  `--hwdec=d3d12va`. Everything above rules out the fence protocol, the
  surface flags, the plane/array-slice math, the open-before-decode ordering
  (the probe opens surfaces while the decoder runs ahead and still matches) and
  pool exhaustion (fatal, never aliasing). Not yet localized; the mapper's new
  "decode fence not signaled at map" line tells whether the renderer is
  sampling decode-behind surfaces at the time, and `--hwdec=d3d11va-copy`
  (D3D11 decode + copy, no shared surfaces) separates "the interop" from "the
  D3D11 decoder itself".
- Before Batch B, every changed TU compiled with the project toolchain
  (clang-cl via `ninja -C build`, no warnings from that code). Batch B TUs
  passed focused `/Zs` syntax checks and the two standalone test executables
  linked and ran, but mpv itself has not been rebuilt in this batch.
- Still pending (manual): Batch B integrated build/tests plus long-run playback
  on the user's library, seeks and
  resolution changes, HDR, and the copy-audit in DOCS/d3d12.md.
- Sandbox limitation (root-caused): wrap-extracted dependency dirs carry
  Windows ACLs that deny the sandbox user (icacls returns "Zugriff
  verweigert" on them) while allowlisted native tools run as the real user;
  harness-enforced, not project-controllable. Full builds therefore need
  Unconfined mode or a user-run command; per-TU compile checks work sandboxed.
  Note `llvm-rc`/`clang-cl` must be on PATH or the `.rc` step fails.
