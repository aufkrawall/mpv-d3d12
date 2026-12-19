# Zero-copy d3d11va interop for the D3D12 renderer

Last verified: 2026-12-19 (implementation compile-checked per-TU; full build +
runtime validation pending manual test).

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
  Sets device-level `MiscFlags |= D3D11_RESOURCE_MISC_SHARED` (legacy DXGI
  shared) so all decode surfaces are shareable - see Driver compatibility. Refuses WARP and adapter mismatch (log line,
  copy fallback kept).
- map: read `AVD3D11FrameDescriptor.sync_decode_value` (via
  `mapper->src->bufs[0]->data`, validated against planes[0]/planes[1]), open
  the surface's shared handle on the D3D12 device
  (`IDXGIResource::GetSharedHandle` + `ID3D12Device::OpenSharedHandle`),
  wrap each plane with `pl_d3d12_wrap` (array_slice = pool index, plane_slice =
  plane), `pl_d3d12_release_ex` waits the decode fence on plane 0.
- unmap: `pl_d3d12_hold_ex` signals the render fence (ordered after the
  frame's sampling), publishes `desc->sync_render_value`, and parks the opened
  resource in a pending list retired once the render fence passes (the opened
  ID3D12Resource must outlive the in-flight GPU work; no cache, so frames
  context recreations cannot go stale).
- All descriptor value access happens under FFmpeg's device lock
  (`device_hwctx->lock`), which also serializes decoder submissions
  (`ff_dxva2_lock` uses the same lock for AV_PIX_FMT_D3D11).

## FFmpeg external-sync patch (build-release.py)

`prepare_ffmpeg_d3d11va_sync()` applies three anchored patches (idempotent,
drift-rejecting, tested in `test/test_ffmpeg_patches.py`):

- `libavutil/hwcontext_d3d11va.h`: appends `sync_decode_value`/
  `sync_render_value` to `AVD3D11FrameDescriptor` and the sync handle/fence/
  context/counter fields to `AVD3D11VADeviceContext` (forward-declares
  `ID3D11Fence`/`ID3D11DeviceContext4`).
- `libavutil/hwcontext_d3d11va.c`: device_init opens both handles with
  `ID3D11Device5::OpenSharedFence` + queries `ID3D11DeviceContext4`;
  device_uninit releases them. Includes `<d3d11_3.h>`/`<d3d11_4.h>`.
- `libavcodec/dxva2.c` (`ff_dxva2_common_end_frame`): before
  `DecoderBeginFrame`, `ID3D11DeviceContext4::Wait(render_fence,
  desc->sync_render_value)`; after `DecoderEndFrame`, `Signal(decode_fence,
  ++sync_counter)` and publish `desc->sync_decode_value`. Guarded on
  `avctx->pix_fmt == AV_PIX_FMT_D3D11`; inactive unless both handles were set.

Both fences are created on the D3D12 side (`ID3D12Device::CreateFence` +
`D3D12_FENCE_FLAG_SHARED` + `CreateSharedHandle`) because handle extraction is
only certain there; FFmpeg only ever opens them. Signaling from the D3D11
immediate context on a D3D12-created fence is the documented interop pattern.

`video/filter/vf_d3d11vpp.c` participates under `#if HAVE_D3D11VA_D3D12`:
waits on `sync_render_value` before its `VideoProcessorBlt` overwrites a pooled
output surface and signals/publishes `sync_decode_value` after it, so
`--deinterlace=auto` hardware deinterlacing of d3d11va frames stays zero-copy
(the auto filter inserter in `filters/f_auto_filters.c` picks `d3d11vpp` for
IMGFMT_D3D11 input, and it now finds this device on the D3D12 VO).

## Driver compatibility (measured on NVIDIA GeForce RTX 5070)

A standalone flag-matrix test (temp/texflags-test.c) showed:

- `D3D11_RESOURCE_MISC_SHARED_NTHANDLE` fails with E_INVALIDARG for EVERY
  bind/format/array combination on this driver (DEC, DEC|SRV, SRV-only,
  array 1 and 8, P010 and NV12) - NVIDIA's D3D11 runtime rejects NT-handle
  shared textures. This was the cause of the original "plays with software
  decoding" report: FFmpeg's frames-init `CreateTexture2D` failed with
  0x80070057 and mpv fell back to software.
- Legacy `D3D11_RESOURCE_MISC_SHARED` works for decoder surfaces, and D3D12
  `OpenSharedHandle` accepts the legacy handle: the opened resource comes
  back with `ALLOW_SIMULTANEOUS_ACCESS` (0x20) and no `DENY_SHADER_RESOURCE`,
  and plane-slice SRVs create cleanly - ideal for cross-device decode/render.
- The two shared fences (created on D3D12, opened on D3D11 via
  `OpenSharedFence`) work unchanged; they are separate objects from the
  texture sharing and always used NT handles.

## Invariants and failure modes

- Same adapter (LUID) is mandatory for the shared handles; mismatch or WARP
  disables the interop with a log line and keeps the copy fallback.
- A frame with `sync_decode_value == 0` (not produced by the synced decoder or
  vpp path) is refused by the mapper (rate-limited error) rather than sampled
  unsynchronized.
- The decoder can only reuse a surface after all pool refs drop, so a
  descriptor's `sync_decode_value` cannot be overwritten while mpv holds the
  frame - the map-time wait is exact, not conservative.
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

## Verification state

- Every changed/new TU compiles with the exact clang-cl commands extracted
  from `build/build.ninja` (both feature-ON and feature-OFF for the guarded
  files); the dxva2.c check used a stub `lcms2.h` because the session sandbox
  denies reads of wrap-extracted subproject dirs (temp/lcms2-stub).
- `python -m unittest test_ffmpeg_patches` (run from `test/`) passes 9 tests.
- User-run build log: the only fatal error was the meson feature check using
  `dependencies: libavutil` (internal deps are rejected in compiler checks) -
  fixed to `include_directories: include_directories('subprojects/ffmpeg')`.
- **Runtime verified** (2026-12-19, after switching to legacy shared handles):
  the 4K120 AV1 file decodes with `Using hardware decoding (d3d11va)` on the
  D3D12 renderer (600-frame run clean, no mapper refusals, no device errors,
  `--gpu-debug=yes` run clean); interlaced MPEG-2 with `--deinterlace=auto`
  decodes hardware and runs `d3d11vpp` with no mapper refusals; `--hwdec=auto`
  prefers `av1-d3d12va` as intended. Pixel-level screenshot comparison was
  not completed (user asked to stop player runs).
- **Build succeeded** (user-run, 2026-12-19 13:37): the fixed check reports
  `has member "sync_decode_fence_handle" : YES`, `d3d11va-d3d12` is in the
  enabled features list, `build/config.h` defines `HAVE_D3D11VA_D3D12 1`, and
  the build reached `[724/725] Linking target mpv.exe` with no failures.
  `build/mpv.com --no-config --version` reports
  `mpv v0.42.0-d3d12-0.1-11-g44d191a5f` (built from the committed HEAD) and
  `--hwdec=help` / `--gpu-api=help` / `--gpu-context=help` list d3d12va,
  d3d11va and d3d12 as expected.
- Still pending: runtime playback validation (manual): progressive and
  interlaced content with `--hwdec=d3d11va`, `--hwdec=auto`, seeks, resolution
  changes, and the copy-audit in DOCS/d3d12.md.
- Sandbox limitation (root-caused): wrap-extracted dependency dirs carry
  Windows ACLs that deny the sandbox user (icacls returns "Zugriff
  verweigert" on them) while allowlisted native tools run as the real user;
  harness-enforced, not project-controllable. Full builds therefore need
  Unconfined mode or a user-run command; per-TU compile checks work sandboxed.
