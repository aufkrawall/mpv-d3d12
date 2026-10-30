# D3D12 deinterlacing

## Current behavior

The native D3D12 / D3D12VA path does **not** currently provide automatic GPU
deinterlacing. Hardware decoding and deinterlacing are separate operations.

- `filter_conf` in `options/options.c` leaves `deinterlace` zero-initialized
  (`no`); field parity defaults to `auto`. `etc/mpv-d3d12.conf` does not
  override deinterlacing. The built executable's `--no-config --list-options`
  confirms both defaults.
- `filters/f_auto_filters.c:deint_process` responds to `deinterlace=auto`
  using each decoded frame's `MP_IMGFIELD_INTERLACED` flag. This is metadata
  detection, not pixel-based comb/telecine analysis. `video/mp_image.c`
  imports that flag and top-field-first from the AVFrame.
- Automatic hardware filter selection covers VDPAU, D3D11, CUDA, Vulkan,
  and VAAPI, but has no D3D12 case. D3D12 falls through to software BWDIF
  (`mode=send_field`) via an autoconverter restricted to software formats.
  `filters/f_autoconvert.c:build_image_converter` inserts a hardware download;
  `filters/f_hwtransfer.c:hwdownload_process` copies the frame to CPU memory.
  FFmpeg's D3D12VA transfer implementation uses `CopyTextureRegion`, a readback
  buffer, and CPU copying. Successful fallback therefore breaks native
  zero-copy operation; an unsuccessful probe logs no available deinterlacer.
- `video/out/vo_gpu_next.c:map_frame` does not set field metadata, and
  `draw_frame` pushes `pl_source_frame` without `first_field`. Consequently,
  libplacebo sees progressive frames and its deinterlacer is not invoked.
  Raw `--pl-options` deinterlace settings alone cannot supply the missing
  field flags, references, or output cadence.

## Native D3D12 video processing

D3D12 provides native GPU deinterlacing separately from video decoding.
Microsoft specifies BOB (spatial line interpolation) and CUSTOM (vendor
high-quality processing). CUSTOM needs the hardware-reported past/future
reference frames; without enough references, processing falls back to bob.
See [Microsoft's deinterlacing capability definition](https://learn.microsoft.com/en-us/windows/win32/api/d3d12video/ne-d3d12video-d3d12_video_process_deinterlace_flags).

The current executable exposes FFmpeg's `deinterlace_d3d12` in
`--no-config --vf=help`; the build has
`CONFIG_DEINTERLACE_D3D12_FILTER=1`. This is a manually selectable video
processor filter, not an automatic branch in mpv. Its source,
`subprojects/ffmpeg/libavfilter/vf_deinterlace_d3d12.c`, selects driver CUSTOM
processing when reported, otherwise BOB. Its defaults are frame-rate output
and processing all frames; field-rate output and interlaced-only processing
are separate options. It creates a VIDEO_PROCESS queue, whose synchronization
and source ownership need review when integrating the native path.

There is also a reference-query build gap: the generated
`build/subprojects/ffmpeg/config.h` has
`CONFIG_D3D12_VIDEO_PROCESS_REFERENCE_INFO=0`. The filter therefore assumes
one past and zero future frames for CUSTOM instead of querying the driver.
The installed SDK 10.0.26100.0 contains the required type/API. FFmpeg's
`configure` probes the type, but the local Meson port only lists the feature
in `config_extra`; it has no corresponding probe. `build-release.py` enables
the processor filters by removing missing dependency checks, but does not
add this reference-info probe. This does not prove CUSTOM fails on the local
GPU; it means reference requirements, and therefore HQ operation, are not
established by successful compilation or filter availability. A build fix
belongs in the maintained shim rather than an ad-hoc dependency edit.

## Libplacebo shader implementation

Libplacebo already has weave, bob, YADIF, and BWDIF shader algorithms.
`PL_DEINTERLACE_DEFAULTS` selects BWDIF in the local checkout, despite a
nearby older comment recommending YADIF. `pl_deinterlace_needs_refs` requires
temporal references for both YADIF and BWDIF. BWDIF is motion adaptive and
combines temporal information with spatial interpolation; its quality in
this mpv D3D12 integration has not been measured because it is not wired in.

Source anchors:

- `subprojects/libplacebo/src/include/libplacebo/shaders/deinterlacing.h`
- `subprojects/libplacebo/src/shaders/deinterlacing.c:pl_shader_deinterlace`
- `subprojects/libplacebo/src/renderer.c:pass_read_image` (per-plane
  deinterlacing) and `pass_init` (acquiring temporal reference frames)
- `subprojects/libplacebo/src/include/libplacebo/utils/frame_queue.h`:
  `pl_source_frame.first_field` splits an interlaced frame into two timed
  fields and supplies the previous/next frames to the renderer.

## Invariants for a future implementation

- Use automatic per-frame interlace/parity flags, progressive passthrough,
  and an explicit parity override. Metadata may be wrong; do not promise
  reliable detection of unflagged combing or inverse telecine.
- Preserve both fields' motion: 25 interlaced frames/s become 50 progressive
  frames/s; 30000/1001 become 60000/1001. Merely enabling a shader does not
  integrate field-rate scheduling with mpv's display-sync/VRR clocks.
- Keep decoded NV12/P010/P012 planes on the renderer's D3D12 device, with
  their precision intact. Native CUSTOM requires capability/reference queries
  and correct VIDEO_PROCESS/decode/renderer fencing. Libplacebo BWDIF is
  another candidate that can use the existing DIRECT queue. Both directions
  need integration and validation; do not assume bob fallback is HQ.
- Prevent the automatic software filter from processing the same frames.
  VO/filter negotiation and `deinterlace-active` must agree with actual work.
- Temporal input lifetimes need explicit ownership. `vo_gpu_next` currently
  shares one base-layer mapper; `ra_hwdec_mapper_map` first unmaps its previous
  source. Libplacebo acquires current, previous, and next frames concurrently.
  Wiring only `first_field` would therefore be insufficient for native
  hardware frames; independent mappings and fence-safe retention are needed.
- Integrate both field identities and reference availability into the
  PRE/POST preparation path, rather than preparing one progressive result
  for a two-field source. Account for retained references in decoder pool
  sizing, seek/flush, EOF, and format/progressive transitions.

## Diagnostics and coverage gaps

`HW-downloading from d3d12` identifies the software conversion path when
automatic deinterlacing is enabled. `deinterlace-active` is a filter-state
guess, not proof of GPU processing or zero-copy. The exposed
`deinterlace_d3d12` filter logs driver CUSTOM versus BOB selection and
`Reference info query not available in SDK, using defaults` when the
reference-query feature is compiled out. That diagnostic is misleading
with the current installed SDK; inspect the generated feature macro.

`TOOLS/d3d12-acceptance.py` has no dedicated deinterlacing cases as of this
audit. Libplacebo has generic shader/frame-queue exercises, but they do not
cover mpv's automatic D3D12 path or prove visual quality. Future coverage
needs TFF/BFF, mixed progressive/interlaced content, field-rate timestamps,
NV12/P010/P012, temporal reference lifetimes, PRE/POST parity, seek/EOF,
and an explicit no-download check. Hardware acceptance must follow the
project's normal counters and GPU P95 gate, including swapchain depth 2.

## Last verified / stale risk

2026-10-30: inspected mpv `cd2623a106`, libplacebo `97371d1759`, current
FFmpeg sources/build configuration, and the existing binary's option/filter
lists. No runtime code changes, build, unit tests, playback, benchmarks,
or acceptance were run. Hardware deinterlacing behavior and visual quality
remain unverified. Recheck selection, mapper ownership, and defaults after
any upstream integration change.
