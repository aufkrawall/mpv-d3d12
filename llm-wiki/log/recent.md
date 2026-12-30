# Recent log

Newest first. Older entries are in [the archive through 2026-08-25](archive-through-2026-08-25.md).

## 2026-12-30 - Released 0.42.0-d3d12-0.6

- Built and published from this machine: 422 unit tests, WARP matrix without failures (12
  of 76 cases need hardware or media and were skipped). libplacebo `50d7709f03`.
- `--d3d12-vrr-report` replaces the special build for VRR reports. Off in the release, on
  in the user's own configuration.

## 2026-12-30 - Review of 0.4 to 0.5+: five fixes

- mpv: preparation of frames stuck after a lost flip, a discontinuity per present without
  frame statistics, no pacing without a present (all in `d3d12-sync.md`). libplacebo: HDR
  peak freezing with a delayed GPU (`hdr-tonemapping.md`), downloads into a destroyed
  mapped buffer.
- **Verified:** each has a test that fails with the old logic, except the call sites in
  `flip_page()` and `get_vsync()`, only their helpers are tested. libplacebo's whole
  `d3d12.c` on WARP. **Open:** playback, and Wayland (not even compiled).

## 2026-12-30 - Dynamic refresh rate of Windows 11: video too fast

- User report (RTX 4080, 60/120 Hz dynamic), reproduced with the shipped configuration on
  the 144 Hz display: estimated rate 60 to 99 Hz, 10 s of video in 2 s. Cause and
  measurements in `d3d12-sync.md` ("Dynamic refresh rate of Windows 11").
- mpv detects it now, uses the real maximum for managed VRR, and paces its presents at the
  reported rate otherwise.
- **Verified:** real display with it enabled: 60 fps with `auto` (120.0 Hz) and `no`
  (60.0 Hz), 24 fps fullscreen, 120 fps, focus lost and regained, `--video-sync=audio`,
  mouse input; all 422 unit tests and the extended WARP matrix. **Open:** the reporter's system, and longer playback while the
  compositor shows the window.

## 2026-12-27 - Cut off picture and video memory after snapping a window

- One cause for both reports: prepared frames ignored the offset of the picture in the
  window. Details in `renderer-resize.md`. Affects all content with black bars.
- **Verified:** new libplacebo test (failed before) and its renderer tests on WARP and the
  RTX; mpv on a hidden desktop with and without VRR. **Open:** the user's own check.

## 2026-12-27 - VRR: timed retries after a refusal

- `auto` tries a refused display again after 10 s, then at growing intervals (max 10 min).
  Details in `d3d12-sync.md`. The user asked for it, and whether it causes stutter: a
  failed attempt can, for about 3 s.
- To find the cause, a debug build records the system when the display does not follow, and
  stops (`MP_D3D12_VRR_REPORT`, same page). Next step: compare its two reports.
- **Verified:** build and focused headless tests with a simulated clock; the report itself
  without mpv. **Open:** playback on a display that refuses, how visible a retry is, and the
  message and exit of the debug build.

## 2026-12-27 - VRR verification: DXGI counters stop, windowed mode still open

- The user tested the entry below: still 144 Hz instead of 120 Hz in windowed mode. Short
  runs on the real display showed that the verification below was wrong, too: it relied on
  DXGI counters that can stop while a display follows, so it could switch off working
  fullscreen VRR ("measured 0.000 Hz"). It measures vertical blanks now.
- Windowed mode did not follow for some minutes, independent of load and build, and later
  did in all 14 windowed runs, also with full CPU load. The cause is outside of mpv and not
  found yet. What was excluded is in `d3d12-sync.md`. Next step: inspect the running
  desktop while it happens.
- Playback runs by the agent need the user's OK (given for this one).
- Load generators: check the load first and add none to a machine that is busy.

## 2026-12-27 - VRR under CPU load

- User report: with high CPU load windowed VRR does not work correctly and may fall back to
  interpolation. No log of it; the causes come from the code, older local logs, a
  model and a latency measurement. Details in `d3d12-sync.md` (three bullets dated
  2026-12-27).
- (Corrected above) The verification of `auto` mode refused displays if presents were irregular; a late
  present was followed by a spike of the refresh rate; normal-priority threads that
  feed the VO waited up to 5.7 ms for a processor.
- **Verified:** incremental build, 11 focused headless tests, and the priority class of an
  idle mpv with the shipped configuration. **Open:** playback on the user's VRR monitor,
  windowed and fullscreen, with CPU load.

## 2026-12-27 - Released 0.42.0-d3d12-0.5

- Built locally from `bf7a7f88a4` and published with `TOOLS/publish-release.sh`: 421 unit
  tests and 73 WARP cases passed, the downloaded assets are identical to the tested ones.
- It ships the judder audit fixes below. Playback validation on real hardware is still
  pending (README "Validation status").

## 2026-12-25 - Judder audit fixes: timing units, PRE/POST split, resize/resume resets, and VRR fallbacks

- **Seconds-vs-nanoseconds unit bugs (`e68fa4b1ba`):**
  - `vo_gpu_next.c:plan_frame()` passed `vo_frame.vsync_interval` and
    `ideal_frame_duration` (seconds) directly to `mp_late_frames_plan()` (ns),
    truncating `max_block` to 0 ns, blowing up `missed_vsyncs()`, and blocking
    late-mode exit forever. Fixed via `vo_frame_to_late_draw()` in
    `frame_slots.h`, plus overflow clamping before `llrint()` and
    `mp_late_frames_resized()` on output size changes.
  - `vo.c:retime_frame_for_display_grid()` (moved to `frame_slots.h` as
    `vo_frame_retime_display_grid()`) compared `frame->vsync_interval > 1`
    (always false for seconds) and overwrote `vsync_interval` with nanoseconds.
    Now rescales `ideal_frame_vsync_duration` properly and keeps
    `vsync_interval` in seconds.
- **Prepare-ahead phase split (`f12e2e271f`):**
  - `vo_gpu_next.c:prepare_frames_ahead()` now runs at most one prepare phase
    (`POST` or `PRE`) per flip whenever `vo_frame_split_prepare()` holds
    (`ideal_frame_duration >= 1.95 * vsync_interval`), eliminating back-to-back
    PRE+POST spikes that pushed managed VRR into `Present(1)` cooldowns while
    retaining both phases per flip near 1 refresh/frame. Also fixed fallback
    `vsync_duration` units when `mix.vsync_duration <= 0`.
- **D3D12 resize, DISJOINT, resume, redraw, and failed-swap timing (`45a8648d9e`):**
  - Generalized `reset_after_resize()` inside `d3d12/context.c:resize()` for
    fixed-rate, fallback, and VRR modes; preserved confirmed VRR locks across
    same-display resizes; replaced `vo_discard_timing_info()` on resize with
    `timing_discontinuity` (preventing mid-playback `do_redraw()`).
  - Emitted `timing_discontinuity` on `DISJOINT`, `skipped < 0`, `est < 0`,
    and freshly seeded fixed deadlines; preserved VRR pacer feedback across
    transient DXGI stats errors; forwarded `VOCTRL_RESUME` from `vo_gpu_next`
    and handled `VOCTRL_RESUME`/`VOCTRL_REDRAW` in `d3d12/context.c`.
  - Guarded `vo_gpu_next:flip_page()` and `d3d12:swap_buffers()` against
    presenting unrendered backbuffers on failed `start_frame`/`submit_frame`,
    and held unpaused still redraws at `p->last_pts` to avoid backwards
    `pl_queue` steps.
- **VRR unfocused `fixed_hold` and off-grid fallback (`9b2008ca73`):**
  - Let `vrr_finish_fixed_settle()` settle focus-loss bridges (with a 3 s
    timeout) and return unfocused playback to physical refresh + interpolation
    + late mode.
  - Returned 0 from `mp_d3d12_vrr_fixed_rate()` when `divisor == 1` (e.g.
    120 Hz on 144 Hz) instead of pacing `Present(1)` off-grid with pulldown
    judder, and seeded `divisor > 1` fallbacks from the settled measured rate.
- **Verified:** incremental `ninja -C build mpv.exe mpv.com` + 8 test binaries
  compiled cleanly with 0 warnings in touched files; 11/11 headless unit tests
  passed (`dxgi-present-sync`, `dxgi-vsync`, `frame-slots`, `paused-refresh`,
  `av-phase`, `d3d12-vrr`, `late-frames`, `display-sim`,
  `d3d12-acceptance-vrr`, `doc-defaults`, `acceptance-defaults`);
  `build/mpv.com` feature lists verified headlessly. Manual playback / hardware
  acceptance not run (per policy).

## 2026-12-25 - Released 0.42.0-d3d12-0.4

- Built locally from `073fd8d29d` in 7 minutes: 421 unit tests and 61 WARP cases passed, the
  downloaded assets are identical to the tested ones.
- **Private paths:** `mpv.exe` and the acceptance report of all earlier releases contained the
  home directory of the build machine. The sources were Rust (`--remap-path-prefix`), the
  configuration strings of mpv and FFmpeg, and the .pdb path (`/PDBALTPATH`). `package()`
  refuses to build a release that still has any.
- The user had the older releases (0.1, 0.1-merge, 0.2, 0.3) deleted on GitHub because of
  that. Their tags still exist.
- **Stale subrandr:** Meson's custom commands use `restat`, so ninja skips everything after
  a command that does not write its output. `subrandr.stamp` was never written, and updates of
  the library were not linked into existing build directories.

## 2026-12-25 - Tests do not depend on the load, the monitor or the driver anymore

The user asked for tests that pass no matter how busy the machine is, that are headless,
and that simulate the hardware. Rules in `AGENTS.md`, details in `overview.md`:

- **Simulated display** (`--d3d12-test-display`) for all functional WARP cases, on a desktop
  that is never shown. Real display timing only on request (`--display-timing`).
- **No verdict from real time:** cases end when the log has what they need, scripts wait for
  events, and pacing has unit tests with a made-up clock (`paused-refresh`, `display-sim`).
  The retry is gone. `d3d12-pause-refresh-cadence` became `d3d12-pause-refresh-state`.
- **Timeouts only end hangs.** `publish-release` and `subproject-git` start hundreds of
  processes: 9 and 19 s normally, but more than 300 s with 32 busy processes on 16
  processors. Hence `-t 30`.
- **libxml2 `runtest`** "leaked bytes" was a race in the test (state freed by a thread
  after it was joined), patched at build time by `build-release.py`.
- **`TOOLS/stress-tests.py`** found more load dependencies than reading the code did:
  libplacebo logs "disabling interpolation" whenever refreshes are skipped, and
  `vo_gpu_next` did not log the VRR state while the mode for slow GPUs was active.
- **Slow machines and `frame-gen-blend`:** WARP then shows fewer images than the video has
  frames, so there is nothing to generate (one run needed 220 s). It loops the clip. The
  overlay script also failed because its message expired before it was renewed.

## 2026-12-25 - First 0.42.0-d3d12-0.4 release run: four acceptance failures

- **`ewa-lanczos-*-antiring` (3 cases):** stale marker. They required
  `cfg_antiring`, which disappeared with the polynomial polar sampler; the logged
  shaders did contain the anti-ringing block. They now match a GLSL statement of
  that block, and the unit test `acceptance-shader-markers` compares it with the
  libplacebo source, so the next sampler change fails there first.
- **`d3d12-pause-refresh-cadence`:** CPU contention, no regression. WARP renders on
  the CPU, and the case got 107 Hz of 144 Hz in the release run. Alternating runs of
  this build and the released 0.3: 114 / 120 Hz while the CPU was at 100 %, then
  145 / 144 Hz twice.
- **`build-release-infra` (second run):** hit the default timeout (30 s, doubled by
  `-t 2`) while another project's `clang-tidy` used all cores. No hang: it needs 50 s
  under full load. Split into four tests since.

## 2026-12-25 - Full D3D12 / D3D12VA / VRR / HDR / D3D11VA audit fixes

- **libplacebo (`subprojects/libplacebo`, branch `d3d12`, 3 commits):**
  - **D3D12 GPU backend:** fixed `pl_d3d12_wait_fence()` infinite busy-loop on
    device removal (`ctx->is_failed`), checked `UINT64_MAX` in
    `pl_d3d12_poll_fence()` / `pl_d3d12_idle()`, auto-submitted open command
    lists in `pl_d3d12_wait_fence()` when `value > p->last_submit`, fixed PBO
    `buf_p->last_use` stamping order in `pl_d3d12_tex_upload()` /
    `pl_d3d12_tex_download()`, routed `pl_d3d12_tex_download()` into
    `host_mapped` (UPLOAD heap) buffers through READBACK staging, scheduled
    emulated PBO download callbacks on GPU completion, gated
    `pl_d3d12_buf_poll()` / `pl_d3d12_tex_poll()` submits on
    `last_use > p->last_submit`, added `defer_submit` to `pl_d3d12_hold_params`
    for batched multi-plane holds, emitted UAV barriers for UAV->UAV in
    `pl_d3d12_record_bufs()`, added descriptor layout + `num_workgroups_binding`
    to `d3d12_pass_cache_signature()` plus defensive `has_uav`/`has_srv`/`has_rtv`
    checks, and included `debug_dev2` in `pl_d3d12_report_dred()`.
  - **D3D12 swapchain:** copied only static HDR10 mastering/light-level fields
    and only for HDR transfers in `output_color_space()`, enabled HDR10
    metadata for scRGB (`pl_color_transfer_is_hdr(output.transfer)`), and
    dropped failed `pl_d3d12_hold_ex` backbuffer wrappers in `sw_submit_frame()`.
  - **Renderer & HDR peak detection:** flushed `pass_peak_flush()` after fused
    `allow_delayed=true` dispatches (`pl_render_image` / `render_frame_cached`),
    replaced single `obj->peak.buf` with a 4-slot `pending[]` FIFO so pipelined
    frames never drop in-flight histograms, quantized `scene_avg`/`scene_max`
    in `pl_get_detected_hdr_metadata()`, restored upstream smoothstep hysteresis
    when `rise_rate == 0 && fall_rate == 0 && scene_cut_spatial == 0`, rejected
    integer plane formats in `hdr_record_peak_next()`, clamped `max(tm_o, 0.0)`
    / `max(tm_ox, 0.0)` before HLSL `pow()`, destroyed `prepare_fbo` in
    `pl_renderer_flush_cache()`, and keyed `mix_synth` reuse on
    `frame_metadata_key(ptarget, true, 0)`.
- **mpv (branch `d3d12`, 4 commits):**
  - **Win32 EDID & DisplayConfig:** fixed HDMI 2.1 HF-VSDB byte offset
    (`len >= 10`, `payload[8]`/`payload[9]` past gaming-flags `payload[7]`) and
    changed `displayconfig.c:get_path()` to `continue` on `GetDeviceInfo` errors.
  - **D3D12 VRR & VO:** required explicit CTA adaptive-sync or DisplayID 2.0
    EDID source in `mp_d3d12_pause_refresh(AUTO)`, guarded
    `vrr_prepare_settling_fallback()` on `sync_interval == 1`, cleared stale
    `fixed_rate` when retry-blocked or disqualified beyond focus loss, capped
    `mp_d3d12_vrr_scanout.unfinished` at 16, guarded `vrr_sleep_until()` for
    `left_ns < 100`, and made `vo_internal.vrr_active` an `atomic_bool`.
  - **D3D12 hwdec & D3D11VA sync:** batched multi-plane `pl_d3d12_hold_ex()`
    calls with `defer_submit`, held `device_hwctx->lock` continuously across
    `Wait`/`VideoProcessorBlt`/`Signal` in `vf_d3d11vpp.c` with HRESULT checks,
    checked `Wait`/`Signal` HRESULTs in the FFmpeg `dxva2.c` patch
    (`build-release.py` + `subprojects/ffmpeg/libavcodec/dxva2.c`), and drained
    `pl_gpu_finish()` in `hwdec_d3d11va.c:uninit()`.
  - **`vo_gpu_next`:** skipped wasted `PL_PREPARE_POST` during frame-gen.
- **Verified:** incremental `ninja -C build mpv.exe mpv.com`, 13 targeted
  headless mpv unit tests (`w32-edid`, `w32-vrr-snapshot`, `d3d12-vrr`,
  `dxgi-present-sync`, `dxgi-vsync`, `frame-slots`, `late-frames`,
  `d3d11vpp-caps`, `d3d11va-pool`, `ffmpeg-source-patches`, `doc-defaults`,
  `acceptance-defaults`, `d3d12-acceptance-vrr`), and the full libplacebo D3D12
  WARP + Debug Layer + GPU suite (`d3d12.c` + `gpu_tests.c`) with new
  regression tests (which also caught and verified a PBO `last_use` ordering
  fix in `gpu_tex.c`).

## 2026-12-25 - Code-review follow-up fixes for the 2026-12-23 mpv and libplacebo batches

- **libplacebo (`447e5c8ae7`, `18e14be5dd`, `56c21110cc`):**
  - `polar_sample_loops()`: guarded zero weight sums (`wsum`/`pw`/`qw`) for
    narrow blur/radii (`< sqrt(0.5)`) across scalar and vector channel masks, and
    made `polar_antiring` a dynamic uniform so live `--scale-antiring` changes do
    not recompile.
  - `hdr_record_peak_next()`: bounded sampling/dispatch to `image->crop` via a
    dynamic `peak_origin` uniform (excluding decoder alignment padding) and fell
    back to the fused pipeline for pre-tone-map user hooks (including
    `--video-range-conversion` at `PL_HOOK_RGB`) and `BT.2020-C`.
  - `d3d12/gpu_buf.c`: kept `pl_d3d12_buf_poll()` polling `last_use` when
    `stage_readback()` fails instead of returning idle, and waited for
    `src_p->last_use` before reading mapped `src` in `pl_d3d12_buf_copy()`.
- **mpv (`63324af8d3`, `3fbdf8c74a`):**
  - Moved absorbed `plan_frame` skip accumulation to `vo.c` (`vo_frame.planned_skips`),
    cleared `planned_skips`/`reported_skips`/`present_sync_rearming` in
    `reset_vsync_statistics()` and `vrr.scanout` on VRR resets, reset
    `mp_late_frames` on `timing_discontinuity` and failed acquire/submit, and
    ignored `<= 0` frame durations in late-mode exit tracking.
  - Fixed startup warmup mutating `mix.frames[]` in place without shifting
    `signatures`/`timestamps`, and freed unowned hwdec mappers immediately on
    `reconfig()` to software frames.
- **Verified:** incremental `ninja -C build mpv.exe mpv.com`, targeted headless
  mpv unit tests (`dxgi-vsync`, `frame-slots`, `late-frames`, `d3d12-vrr`,
  `gpu-range-conversion`, `gpu-scaling`), and the full libplacebo D3D12 + GPU
  test suite (`test.d3d12.c` + `gpu_tests.c`) compiled and passed on D3D12 WARP.

## 2026-12-23 - Audit of the D3D12/D3D12VA code in mpv and libplacebo, and fixes

- **Scope:** renderer, D3D12 backend, hwdec interop, display-sync controller,
  frame generation, release tooling. User-visible results are in `CHANGELOG.md`;
  the durable rules went to `hdr-tonemapping.md` (early peak), `d3d12-sync.md`
  (submission/lifetime rules, core wakeup, prefill), `d3d11va-interop.md` (cache
  lifetime), `frame-generation.md` (timing) and `display-color.md` (key binding).
- **libplacebo changes live in our fork** (`subprojects/libplacebo`, branch
  `d3d12`) and must be pushed there before a release is built from a fresh clone.
- **libplacebo's own test suite had not been compiled for a while:** the timestamps
  in `src/tests/gpu_tests.c` were still `float`, two peak detection expectations
  predated the asynchronous flush and the 10-bit PQ quantization, and the
  swapchain test expected the tearing flag to depend on the sync interval. All
  fixed; the D3D12 suite passes on WARP, also with resource binding tier 1 forced.
- **Pattern worth remembering:** three wrong statements in docs and comments came
  from reading `#` lines in `etc/input.conf` as comments. They are active.
- **Live resize** (`renderer-resize.md`): the picture resizes live again while dragging
  the window edge.
- **Crash found on the way (libplacebo):** the key of a prepared frame read the
  neighbors of neighboring frames, which `pl_queue` may have freed. Only affects
  deinterlacing through `pl_queue`, which mpv does not use. It only showed up with
  several test suites running at once, so do that when changing the renderer.
- **Not changed, with reasons:** wrap subprojects keep following upstream branches (deliberate policy, recorded in
  `build-inputs.txt`); the shorter A/V drift time constants are deliberate.
- **Needs playback validation by the user:** HDR10 brightness, A/V offset and
  mistimed frames after start and seek (display-resample, with and without VRR),
  startup with D3D12VA/D3D11VA, video memory after switching from a hardware to a
  software decoded file, frame generation at 24 to 60 fps, smoothness while
  dragging the window edge.

## 2026-12-23 - Late mode for overloaded GPUs, faster EWA shader

- **Report:** with tearing gone (entry below), the picture still jumped back and forth
  at 100 % GPU load, and downscaling was still too expensive.
- **Judder:** cause, rules and numbers are in `d3d12-sync.md` ("Late mode"). The
  simulation in `test/late_frames.c` reproduces the report; use it before touching the
  scheduling. A check on the real GPU still found a case that it had missed (queue
  full of repeats, GPU idle whenever the next draw starts), now a test as well.
- **Scaler:** one shader with polynomial weights for all sizes, see
  `renderer-resize.md`. This replaced the unrolled upscaling shader of the same day.
- **Benchmark trap:** `getenv()` per pixel made a scaler benchmark look like a stall
  caused by another program. Read the settings once.
- **Checks:** 413 unit tests, libplacebo suites on D3D12 and D3D11 (two copies each)
  and with resource binding tier 1. libplacebo must be pushed before or with mpv, as
  mpv needs its new `pl_d3d12_idle()`.
- **Needs playback validation by the user:** overload with VRR engaged and with
  `--d3d12-vrr=no`, A/V sync afterwards, OSC during playback, and that late mode
  never starts at normal load.

## 2026-12-23 - Late frames at 100 % GPU load

- **Report:** strange judder that can look like tearing when the GPU is overloaded.
  Cause and rules are in `d3d12-sync.md` ("Late presents never tear" and the two
  entries after it). An older log of an overloaded run on this machine showed the
  state: VRR locked, 36 to 75 unfilled slots per second, up to three frames
  dropped at the same moment.
- **Verified** by unit tests (`d3d12-vrr`, `frame-slots`), the libplacebo suite and an
  offline model only. **Needs playback validation by the user:** overload with VRR
  engaged and with `--d3d12-vrr=no`.

## 2026-12-21 - 0.42.0-d3d12-0.3 released locally; host VRR state broke acceptance

- **Release:** `v0.42.0-d3d12-0.3` on commit `0a29e4c872`, built on this machine
  with the new `python build-release.py --release` path, published with
  `TOOLS/publish-release.sh` (`BUILD_HOST='a local Windows x64 build machine'`),
  not draft, not prerelease, marked Latest. Assets: `mpv-windows-x86_64.zip`
  (35 148 884 B, 10 entries) and `d3d12-acceptance.json` (714 319 B).
  `mpv --version` reports `mpv v0.42.0-d3d12-0.3`. The C binary is identical to
  the first (failed-acceptance) run: moving the tag from `61c5f0baa7` to
  `0a29e4c872` changed only Python/docs/tests, so `vcs_tag` output and every
  object were unchanged.
- **First `--release` run failed at acceptance with 8 cases; one host cause.**
  The panel states a CTA adaptive-sync range (48.0-144.0 Hz, monitor 1), the
  shipped `d3d12-vrr=auto` engaged at 72 Hz, and the NVIDIA driver never varied
  the refresh rate for the windowed test process: `D3D12 VRR: display did not
  follow the declared 72.000 Hz (measured 143.974 Hz, panel nominal 143.963 Hz,
  monitor 1); VRR is probably disabled for mpv in the driver profile. Reverting
  to synchronized presentation`. Consumers of that engagement then failed:
  - `interpolation-{oversample,linear,mitchell,catmull_rom,gaussian,bicubic}`
    forbid `VRR presentation active, disabling interpolation`, which the
    renderer logs by design while engaged. **They can never pass on a
    VRR-capable display that states a range** - with or without a working
    driver path - so the pin, not the driver, was the real gap.
  - `d3d12-vrr-auto-stated-range-gate` needs "display locked at" or "auto not
    engaging"; engaged-then-reverted satisfies neither.
  - `d3d12-pause-refresh-cadence` measured `119.005 Hz` against a *reported*
    `display 72.000 Hz` - the declared VRR nominal, not the physical 143.963 Hz
    grid (238 presents in 1.992 s). `119/143.963 = 0.826` sits inside the
    check's 80-125% band, so only the polluted display rate caused the failure.
  The earlier 0.2 CI run was green because the runner's virtual display states
  no VRR range, so auto never engaged there.
- **Harness fix (commit `0a29e4c872`):** `--d3d12-vrr=no` pinned in
  `interpolation-*`, `display-fps-override-mismatch` and
  `d3d12-pause-refresh-cadence`; new `TestCase.environment_skip` as
  `(regex, reason)` pairs, only honored on a clean exit (`exit_code == 0`, not
  timed out), recorded as `skipped: true` with `reason` and
  `environment_skip_evidence` in the report and a `SKIP <case>: <reason>` line
  on the console - never as a pass. `d3d12-vrr-auto-stated-range-gate` uses it
  for the driver-refusal revert. A display that does follow keeps the normal
  pass/fail path; a crash or timeout keeps its failure.
- **`publish-release.sh` provenance hole closed:** the notes claimed "All Meson
  unit tests and the D3D12 WARP acceptance matrix passed in this run" whenever
  a report file existed, regardless of its contents. It now reads the report's
  `passed` flag, refuses a report that records failures unless
  `ALLOW_FAILED_ACCEPTANCE=1`, and otherwise points the notes at the attached
  report. (A report without the flag, i.e. an older schema, is refused too.)
- **Green run:** 409/409 Meson tests, acceptance 59 passed / 13 skipped / 0
  failed across 72 cases. The 13 skips are 12 WARP-only harness cases plus the
  one environment skip. The 12 skipped-in-WARP cases (`hdr-*`, `deinterlace-*`,
  `frame-gen-*`, `post-seek-avsync`, `range-conversion-hooks`) remain covered
  only by hardware-mode runs.
- **Still unverified on hardware:** the managed-VRR path itself. Until the
  driver actually varies the rate for mpv (windowed G-SYNC profile), the
  auto-gate case skips and "declared rate becomes real present spacing" has no
  local evidence.

## 2026-12-21 - Local machine is the default release producer; CI demoted to hand dispatch

- **Trigger:** the account's included Actions minutes kept running out, and a
  tag-triggered Windows release job costs roughly two hours of billed minutes
  (Windows runners bill 2x). Both tag runs on 2026-12-20 burned that budget,
  and the publish job was finally refused outright by billing
  ("recent account payments have failed or your spending limit needs to be
  increased"). Spending is a structural problem, not a workflow bug.
- **Decision:** the default procedure builds on this machine. The workflow
  keeps the same steps as the fallback, dispatched by hand: `push: tags: ['v*']`
  is replaced by `workflow_dispatch` with a required `tag` input (renamed
  `windows-release-on-tag` -> `windows-release`), so a tag push now spends
  nothing. All three jobs check out `${{ inputs.tag }}`; the publish job resolves
  the target commit with `GITHUB_SHA="$(git rev-parse HEAD)"` because a
  dispatched run executes on a branch, where `github.sha` is the branch tip, not
  the tag commit.
- **`build-release.py --release` is the new gate.** It refuses an untagged or
  dirty `HEAD` (moved from the `preflight` job; `vcs_tag` bakes
  `git describe --tags --dirty` into `mpv.exe`, so a wrong tree cannot be fixed
  by renaming a release), refuses `--skip-setup`/`--skip-build`/`--no-package`,
  runs `meson test -C build -t 2` and the WARP acceptance matrix, and packages
  `dist/mpv-windows-x86_64.zip` + `dist/d3d12-acceptance.json` - the CI asset
  names, so `TOOLS/publish-release.sh` needed no path special case. The dated
  `-merge.` zip name stays for development builds.
- **Provenance:** `publish-release.sh` gained `BUILD_HOST` (default: the
  GitHub-hosted runner images) because its notes hardcoded that sentence; a
  local release passes its own host, so the notes never claim a CI run that did
  not happen. The `--release` run prints the full publish command.
- **Bug found by the new test:** `$BUILD_HOST` was first placed inside the
  quoted `<<'EOF'` heredoc, so it would have shipped as a literal
  `$BUILD_HOST` in the notes. Caught by the `test_publish_release.py` provenance
  checks; the provenance bullet now lives in its own unquoted heredoc.
- **Coverage added:** `test/test_build_release.py` `ReleaseGateProduction`
  (clean tagged HEAD passes, untagged/wrong-tag/dirty/invalid-version refuse,
  `--release` rejects the resume flags) and `test/test_release_workflow.py`
  now asserts the dispatch-only trigger, `inputs.tag` checkouts, no
  `github.ref_name` or `github.ref }}` left, and the resolved publish target.
- **Validation actually run:** `python test/test_build_release.py` (83 tests,
  OK), `python test/test_release_workflow.py` (all checks), and
  `python test/test_publish_release.py` (all behavioral checks). No build,
  Meson test, mpv playback, acceptance or publish was run for this change, and
  no release was cut with it.
- **Next:** the first release cut this way (`--release` -> push tag -> publish)
  is unproven end to end; expect the first run to be watched for the tag-gate
  and packaging steps, which are covered only by the unit tests above.

## 2026-12-20 - 8K D3D11VA fixed with capability-derived reserve

- **Root cause proven:** the previous 30-surface 8K P010 array allocated, but
  the unconditional 16-surface temporal reserve raised it to 46 (about 4.30
  GiB), which failed `E_OUTOFMEMORY` on the RTX 5070 despite 11.66 GiB dedicated
  VRAM. The same 46 surfaces held in smaller chunks allocated, proving a
  per-resource limit rather than insufficient total VRAM.
- **Chunking rejected and reverted:** global DXVA indices crashed in
  `SubmitDecoderBuffers` (`dxva2.c:1092` in the prototype). Local slice indices
  allowed submission but produced 7/30 frames that did not match independent
  software hashes once references crossed chunks. Matching D3D11/D3D12 readback
  alone could not detect this. All prototype FFmpeg edits were reverted; no
  chunking change is retained.
- **Final policy:** `video/d3d.c` queries progressive/TFF/BFF processor caps at
  the actual frame size. `mp_d3d11vpp_compute_temporal_reserve()` applies the
  real filter selector to passthrough/BOB/BLEND/adaptive/mocomp/IVTC and includes
  the refqueue's minimum one-frame PTS lookahead. Any query failure uses the
  static 16-surface fallback. The reserve is magic-tagged in
  `AVHWFramesContext.user_opaque`, included in cache equivalence, and enforced
  by `vf_d3d11vpp` on every later selection so mode/scale/capability changes
  fail loudly instead of exhausting the pool.
- **8K result:** the RTX 5070 reports 2 past + 1 future for all three frame
  formats, so `R=3`. The shipped AV1 example (`B=9,V=11,Q=8`) computes
  `E=14+3+8=25`, `N=9+25-1=33` instead of 46. A standalone 33-surface allocation
  succeeded, and a real single-array 8K AV1 decode held 30 frames with zero
  luma/chroma hash mismatches against software. Forced-deinterlace modes and
  quality are not reduced.
- **Validation and remaining gates:** affected objects and the incremental
  player/test build passed; `d3d11vpp-caps` and `hwdec-pool` exited 0; Python
  passed 8/8 pool-log and 4/4 decoder-source tests. All 407/407 Meson tests
  passed, including the new-binary acceptance-defaults smoke test. Real mpv 8K
  playback with the integrated 33-surface reserve is now user-confirmed. Opt-in
  H.264 toggle/max-ref cases and the 17-versus-16 plus 4-versus-3 current-frame
  overlap proofs remain pending. No matched d3d11va/d3d12va efficiency benchmark
  has been run, so performance parity is not claimed. The successful standalone
  decode is not represented as an mpv acceptance run.

## 2026-12-20 - Option A selected: static 16-surface reserve finalized

- **User-selected behavior:** option A keeps the static 16-surface D3D11VA
  temporal reserve so runtime deinterlace insertion remains guaranteed without
  pool-resize reinit. The memory/availability cost is accepted intentionally:
  some previously working non-deinterlaced configurations can now be rejected
  above 64 surfaces. This is not an unresolved arithmetic bug. Over-budget
  configurations fail initialization loudly with thread/queue/VO-retention
  reduction advice; default 4 to `--hwdec-threads=1` frees 3 surfaces, not 16.
- **No design iteration:** the corrected formula remains `B=17+T`,
  `E=max(6,V+3)+16+Q`, and `N=B+E-1=32+T+max(6,V+3)+Q`, including the existing
  extra-1 accounting. The reserve is not conditional on the initial
  deinterlace option, and reference caps/quality are unchanged. Accepted hint
  removal, mode-0, assertions, probe comment, and drain state are preserved.
- **Remaining proof gate:** `RateConversionCapsCount==0` remains documented as
  `NO_CAPS`. The real refqueue's 17 held images at 8/8 are unit-proven, but
  current-frame overlap with the 16 reserve plus extra-1 is not. Hardware
  max-ref proof is still required; the unit test does not establish pool
  sufficiency. Final source review found no new concrete correctness bug.
- **Integration ownership:** the orchestrator owns the full incremental build,
  validated executables in the main build folder, new-binary smoke, and all
  opt-in H.264/hardware checks. No build or hardware run was performed here.
- **Final lightweight validation:** `vd_lavc.c` and `refqueue.c` passed
  recorded-flag clang-cl `/Zs` checks. `deinterlace-queue`, `hwdec-pool`, and
  `d3d11vpp-caps` linked and exited 0 in normal and NDEBUG builds, including
  the real 17-frame maximum-hold assertion. Python passed three decoder-source
  tests, seven D3D11VA log-parser tests, one documented-defaults test, and four
  acceptance-default tests (explicit binary skip without `MPV_BINARY`; all four
  with an older main-checkout binary not containing this revision). Python
  compilation and `git diff --check` passed. No main-folder executables were
  produced in this session.

## 2026-12-20 - Batch B second re-review: thread-aware budget

- **Budget premise corrected:** FFmpeg adds `avctx->thread_count` whenever
  `FF_THREAD_FRAME` is active. H.264/HEVC therefore uses base `17+T`, not a
  universal 17. `--hwdec-threads=1` has `T=0`, default 4 normally has `T=4`,
  and explicit higher values add that count. `--hwdec-threads=0` detects cores,
  adds one when there is more than one, and caps at 16, so it is
  machine-dependent. With `V` VO refs and queue `Q`, the unchanged extra-1 rule
  gives `N=32+T+max(6,V+3)+Q` and boundary `T<=32-max(6,V+3)-Q`.
- **Corrected examples:** `V=20,Q=8` gives 63 at `T=0`, 64 at `T=1`, 65 at
  `T=2`, 67 at default `T=4`, and 71 at explicit `T=8`. Gpu-next `V=19,Q=8`
  gives 62/64/65/66 at `T=0/2/3/4`; lower `V=2,Q=8` gives 50 at default 4.
  Reducing active threads by one frees one surface; default 4 to option 1 frees
  3, not 16. `test/hwdec_pool.c` now covers these cases instead of claiming a
  universal 63/64/65 boundary. Production already used FFmpeg's returned pool
  size; the allocation log now also reports active frame threads, and
  `TOO_LARGE` advice includes threads, queue, VO retention/fixed base, and
  d3d12va/d3d11va-copy.
- **Availability question at review time (resolved by option A above):** the
  always-16 reserve could reject heavy configurations even without
  deinterlacing, including default-4 `V=19/Q=8` at 66 and `V=20/Q=8` at 67.
  The user has now explicitly accepted that memory/availability tradeoff.
  No conditional initial-deinterlace reserve or quality/reference-cap reduction
  was introduced.
- **Max-ref and selector notes:** the real refqueue reaches 17 images at 8 past
  + current + 8 future, now proven by `test/deinterlace_queue.c` and a once-per-
  configuration debug record. Whether the current image always overlaps the
  existing extra-1 surface at maximum simultaneous retention remains an open
  hardware gate; a possible one-surface shortfall is not claimed resolved.
  `RateConversionCapsCount==0` now reports `NO_CAPS` instead of processor-0
  fallback, and that minor behavior change is documented.
- **Integrated coverage added, not run:** opt-in
  `--d3d11va-pool-check=basic|max-refs|all` generates a real H.264 fixture.
  Basic checks default-4 base 21 and one allocation across insert/remove
  toggles; heavy validates a fitting allocation or correct fail-loud rejection;
  max-refs requires a driver exposing 8/8 and checks the real 17-frame hold
  without exhaustion, keyframe waits, or pool reallocation. Headless parser
  tests cover the log arithmetic and derived boundary. No hardware or mpv
  playback was run.
- **Validation actually run:** `vd_lavc.c` and `refqueue.c` passed recorded-flag
  clang-cl `/Zs` checks. `deinterlace-queue` linked and exited 0 in normal and
  NDEBUG builds, including the 17-frame maximum-hold assertion; `hwdec-pool`
  and `d3d11vpp-caps` also exited 0 in both modes. Python passed three
  decoder-source tests, seven D3D11VA log-parser tests, one documented-defaults
  test, and four acceptance-default tests (explicit binary skip without
  `MPV_BINARY`; all four with an older main-checkout binary not containing this
  revision), plus Python compilation and `git diff --check`. No full build,
  Meson test, mpv playback, acceptance, release command, or hardware probe was
  run. Integrated compilation, new-binary smoke, and all opt-in hardware cases
  remain required.

## 2026-12-20 - Batch B independent-review revision

- **Release blocker removed:** the runtime `VDCTRL_SET_FILTER_HW_FRAMES`
  high-water path was deleted instead of trying to suppress its keyframe wait.
  Native fixed D3D11VA pools now reserve 16 surfaces (eight past/eight future)
  during initialization in automatic and explicit-base modes. Filter insertion
  and removal have no decoder reinit, keyframe wait or packet-drop path.
  FFmpeg's `d3d11va_create_decoder` creates output views per slice of one array
  texture; `initial_pool_size=0` allocates unrelated single textures and leaves
  the decoder texture unset, so dynamic individual textures are not a valid
  alternative. **Superseded budget claim:** the 63/64/65 example in this entry
  omitted active frame threads and was corrected by the second re-review above.
  The hint removal remains accepted. Option A subsequently accepted the
  always-16 memory/availability tradeoff intentionally; it is no longer an open
  design question. D3D12VA behavior is unchanged.
- **Mode-0 passthrough fixed:** the production processor selector treats mode 0
  like BOB/BLEND and returns zero past/future views even when every processor
  advertises more than eight references. Temporal modes retain the bound and
  actionable fallback errors. The removed callback also eliminates the idle
  dirty-hint stall and the unlocked `track->dec`/`hwdec_priv` residual; no new
  locking scheme was invented.
- **Smaller review items:** `hwdec_pool.c` now uses release-active `mp_require`
  assertions; `acceptance-defaults` has a real `mpv.com --list-options` smoke
  test via `MPV_BINARY` with an explicit skip when no binary exists; share-probe
  comments/docs now state the exact 64x64/one-to-two-slice limit and the 8K/
  30-slice/DecoderBeginFrame residual; the confirmed unreachable inner
  `drain_pending=false` was removed while preserving the reviewed state machine.
  Probe/map failures remain fatal and actionable, with no automatic copy fallback.
- **Validation actually run:** six edited production translation units passed
  recorded-flag clang-cl `/Zs` checks. Focused `deinterlace-state`, `hwdec-pool`
  and `d3d11vpp-caps` executables linked and exited 0; the latter two also passed
  with NDEBUG. Python passed two decoder-source tests, one documented-defaults
  test and four acceptance-default tests (explicit binary skip without
  `MPV_BINARY`; all four with an older main-checkout binary not containing this
  revision), plus Python compilation and `git diff --check`. A direct `git show`
  check confirmed the pre-revision HEAD contained the fixed-pool hint reinit and
  lacked mode 0 in `zero_refs`. No full build, Meson test, mpv playback,
  acceptance, release command or hardware probe was run; integrated compilation,
  new-binary smoke and hardware validation remain required.

## 2026-12-20 - Batch B: deinterlace state, fixed pools, acceptance guards, interop

- **Deinterlace drain/state:** `f_auto_filters.c` now latches the desired
  recreate/release decision across `mp_subfilter_drain_destroy` and advances
  hysteresis only for distinct newly read inputs, not held-frame retries. Reset
  clears the run and pending decision. Yes-to-auto preserves the observed
  progressive history (immediate release only at 120, otherwise the remainder);
  other mode changes start fresh. `test/deinterlace_state.c` drives the real
  filter/subfilter runner with controllable EOF and output backpressure for
  mode/parity drains, 119/120, reset, and re-entry; the pure helper tests remain.
- **Fixed pools (initial implementation, superseded):** queue reservation mirrors
  `max_samples=0 -> 1` and keeps the conservative sample limit. Player/queue/
  filter/pool additions were checked and failed loudly rather than wrapping or
  shrinking. This version reported the D3D11 filter's actual high-water count
  through `VDCTRL_SET_FILTER_HW_FRAMES`; independent review found that the
  resulting fixed-pool reinit could drop up to 96 frames. The revision above
  removes that hint path and uses the checked static 16-surface reservation.
  Requests above 64 surfaces are rejected before FFmpeg can clamp them.
- **Acceptance:** added the ten requested source/master-verified vanilla
  entries, reverse shipped-key validation, and relative+absolute float
  comparison (`rel_tol=1e-4`, `abs_tol=1e-6`). New Python tests prove 0.9813
  accepts 0.981251, 0.0109 rejects 0.01, the current shipped manifest is clean,
  and an extra key fails. Two user-run deinterlace cases were added but not run.
- **Interop:** fixed shared-handle HRESULT checks, cache-ref OOM fallback,
  success-only open counts, rate-limited cache errors, one fence snapshot, and
  D3D12VA-equivalent decode-behind profiling. Sharing probes now cover actual
  format/bind/handle/D3D12-open paths with actionable errors; DecoderBeginFrame
  is explicitly not claimed. `vf_d3d11vpp` reads `sync_render_value` once under
  the device lock for condition and Wait.
- **Validation actually run:** `python test/test_acceptance_defaults.py` (3/3),
  `python test/test_doc_defaults.py` (1/1), and `python -m py_compile` for the
  acceptance scripts passed. Eight affected/new C translation units passed
  clang-cl `/Zs` syntax checks (8/8). Focused temporary link-and-run checks
  passed for `hwdec-pool` and `deinterlace-state`, including drain disconnect /
  backpressure, 119/120 release, resets, and flagged re-entry. `git diff --check`
  passed and generated `__pycache__` was removed. No full build, Meson test,
  mpv, acceptance, release command, or hardware probe was run. Integrated build /
  Meson execution and all hardware paths still need validation; do not treat
  the older runtime entries below as evidence for this batch.
## 2026-12-20 - Review round on the VRR source-gating batch (F1-F9)

Independent review of the `vrr-edid-source-gating` batch; all nine findings
addressed on the same branch:

- **F1 per-monitor blocked set:** the single retry-block slot was defeatable
  by A->B->A monitor oscillation. Now `mp_d3d12_vrr_blocked_set` keeps one
  entry per monitor identity (16 slots) plus an unknown-identity slot;
  visiting B never clears A's block. A rate/focus change on the blocked
  monitor itself still permits one fresh attempt
  (`mp_d3d12_vrr_blocked_clear_monitor`), preserving the pre-set semantics.
  A->B->A regression test in test/d3d12_vrr.c.
- **F2 identity keying:** the monitor identity key is now the displayconfig
  device interface path (`mp_w32_displayconfig_get_monitor_path`) when
  available, falling back to the GDI device name with the within-session
  reassignment caveat documented in code and wiki (the old comments
  overclaimed GDI-name stability). A monitor re-enumerating with a new path
  gets a new identity and does not inherit blocks.
- **F3 engagement is per monitor:** `mp_d3d12_vrr_display_changed()`
  disengages when the engage-time monitor identity differs from the current
  one (plus the pre-existing 0.5 Hz rate rule), so a second same-rate CTA
  monitor is re-verified instead of inheriting the first one's confirmed
  state. Two-monitor test included.
- **F4/F5 pure snapshot module:** pack/unpack and the identity table moved
  from w32_common.c to `video/out/win32/vrr_snapshot.c` (pure, unit tested in
  `test/w32_vrr_snapshot.c`, registered in meson): 20-bit mHz boundaries,
  validate-before-cast (NaN/Inf/huge/negative never reach the integer cast),
  4-bit source and 20-bit monitor clamping, packed-zero behavior, identity
  stability across key churn.
- **F6/F7 acceptance scanning:** event scanning uses log-file-formatted lines
  only (mpv's --log-file always prefixes "[%8.3f][%c][%s] ", the console copy
  does not), so run_case()'s log+console concatenation cannot duplicate or
  truncate outcomes; console-only captures fall back to all lines. Pacing is
  judged per engagement interval (lock -> next state-change line), so one
  converged interval cannot mask a later un-paced one; the residual
  limitation (sync lines carry no monitor token; correlation is per interval)
  is documented in the docstrings.
- **F8 committed tests:** `test/test_d3d12_acceptance_vrr.py` (26 scenarios:
  per-monitor correlation, revert=fail, retry-after-mode-change, legacy
  no-token fallback, duplicated/truncated/console-only captures, interval
  masking) registered in test/meson.build as `d3d12-acceptance-vrr`.
- **F9:** the refusal note is tracked with a per-identity bitmask (once per
  monitor per session, A->B->A does not re-warn), and the mis-detection path
  in w32_common.c keeps a displayid source instead of demoting it to none, so
  the refusal reason stays accurate.

Validation here: w32-edid, w32-vrr-snapshot, d3d12-vrr compiled and run green
with the project clang (scratch harness); displayconfig.c, w32_common.c,
context.c, vrr_snapshot.c, d3d11_helpers.c, vo.c pass clang -fsyntax-only;
26/26 acceptance scenarios pass; an F6 mutation check confirms the old
whole-capture scanner fails the truncated-tail fixture the new scanner passes.
Full build / meson test / hardware acceptance remain with the orchestrator.

## 2026-12-20 - VRR auto gated on the EDID range *source*; per-monitor identity

Batch A of the 72-commit review (branch `vrr-edid-source-gating`). The review
found that `mp_d3d12_vrr_target()` gated auto on `vrr_floor > 0` while
`edid.c` falls back to the base-block 0xfd Display Range Limits descriptor -
which fixed-refresh panels carry - so auto could tear-present on a fixed-rate
display for up to the 3 s confirmation window before reverting.

- **Source-aware range:** `mp_edid_vrr_range()` now reports `enum
  mp_edid_vrr_source` (none / range-limits / cta-adaptive-sync / displayid)
  alongside the numbers. The source propagates through `displayconfig.c`,
  `w32_common.c` (packed into the same atomic word as the range ends:
  20+20 bits millihertz, 4 bits source, 20 bits monitor identity),
  `struct voctrl_vrr_range`, `mp_d3d12_vrr_input`, the auto gate and the
  refusal logging. Auto engages only on `cta-adaptive-sync`; the numeric floor
  still serves `yes`, pause-refresh and multiple selection unchanged.
- **DisplayID 2.0 Adaptive-Sync detected, not parsed:** tag 0x2b in a 0x70
  extension block, layout per VESA DisplayID 2.0 / the kernel's
  `drm_displayid.c` iterator (4-byte header at offset 1, data blocks from
  offset 5, structure checksum at 5+bytes). A display stating its range only
  there reports source `displayid`; auto refuses and the log directs to
  `--d3d12-vrr=yes`. Full parsing remains a follow-up.
- **Monitor identity:** the w32 backend keys a session index by the
  displayconfig device interface path when available, falling back to the GDI
  device name with its within-session reassignment caveat documented. The
  index is packed into the same atomic snapshot as range and source, so the
  three cannot pair across monitors. The auto retry block, refusal note and
  engage/locked/revert log lines all carry it; two same-rate monitors no
  longer share a block signature. Pure snapshot tests cover path stability,
  key churn and packed boundaries; real DisplayConfig wiring still needs
  Windows/hardware validation.
- **Acceptance:** `check_vrr_auto_transition` now correlates outcomes per
  monitor via the `monitor N` log token (a refusal on one monitor neither
  masks nor fails an engagement on another), and an engagement ending in a
  confirmation revert is a FAILURE, not an accepted outcome - auto only
  engages on an adaptive-sync statement, so a revert means the panel stated
  VRR and did not follow. The old fixed-fallback health analysis was removed
  with it (unreachable for a pass now). Risk to validate on hardware: WARP
  runs on a CTA-stating monitor will now fail this case if the panel does not
  follow WARP presents.
- **Validation done here:** `test/w32_edid`, `test/w32_vrr_snapshot` and
  `test/d3d12_vrr` compiled and ran green with the project clang (DisplayID
  detection/checksum/revision/CTA-wins, source-gate and retry-block cases,
  packed boundaries and identity churn). `displayconfig.c`, `w32_common.c`,
  `context.c`, `vrr_snapshot.c`, `d3d11_helpers.c`, `vo.c` pass clang
  `-fsyntax-only` against the SDK. `d3d12-acceptance.py` parses and all 26
  committed synthetic log scenarios pass, including duplicated, truncated
  and console-only captures. NOT run: full build, Meson tests,
  mpv/acceptance runs or real DisplayConfig/monitor wiring - integrated
  validation stays with the orchestrator.
## 2026-12-20 - Batch C: build-release.py refresh safety, FFmpeg sync patch hardening, provenance

Implementation batch from the 72-commit review. All changes in `build-release.py`
plus tests and docs; no build or release run (orchestrator validates integrated).

- **Refresh data-loss prevention:** `refresh_subprojects()` used a blanket
  `git checkout -- .` on dirty checkouts, which would destroy manual edits
  alongside script-owned patches. Now every modified file must be registered
  in `SCRIPT_OWNED_PATCHES` and its content must equal `patch_fn(HEAD:file)`;
  anything else refuses with a file list. Return codes checked, dirty flag
  re-verified. `libjxl-cmake` has no script-owned files and is never
  auto-reverted. The x265/shaderc/aom patch logic was factored out of
  `prepare_subprojects()` into named functions so the verification and the
  application share one code path.
- **Shaderc marker bug fixed:** the untracked `p.diff.applied` marker survived
  a refresh that reverted tracked patch edits, and prepare skipped
  reapplication. Patch decisions are now content-driven; the marker only
  caches apply failures (`p.diff.failed`). Scratch-git regression test in
  `test/test_build_release.py`.
- **Refresh coverage derived, not hardcoded:** `branch_tracking_subprojects()`
  treats WRAP_FILES templates as authoritative over stale on-disk drift, then
  adds the effective on-disk graph (following redirects like gperf ->
  fontconfig) and explicit clone sites. Non-SHA/non-tag revisions are
  branch-following; pinned checkouts such as vulkan-loader are excluded.
  Catches `subrandr` and `gperf` which the old literal `master`/`main` check
  missed.
- **`ensure_libplacebo` now ff-only merges:** fetch + checkout without merge
  left behind checkouts behind silently. Now: dirty refusal, fetch, ff-only
  merge of `origin/<branch>`, diverged refusal, submodule update with return
  code check.
- **`sync_submodules` return codes checked:** failures abort before Meson
  setup instead of compiling stale submodule content.
- **Provenance hardening:** `sanitize_remote_url()` strips userinfo and
  redacts absolute local paths before they enter `build-inputs.txt` (which
  ships in the public archive). Wrap file SHA-256 hashes recorded. Consumption
  is classified from root paths in `build.ninja`, with configure-time-only
  inputs called out separately rather than presumed unused. Skipped-build
  repackaging preserves the previous manifest and warns loudly. Local
  `package()` and CI both omit Vulkan DLLs because the loader is static.
- **ccache/build env:** `subprocess.list2cmdline()` for CC/CXX (spaced ccache
  paths). Corrected the Meson clang-cl root-cause comment (hardcoded empty
  launcher list, not detect_ccache failing). Reconfigure compares the complete
  cached and new compiler token lists in both directions and documents the
  one-time manual `meson setup --wipe`.
- **FFmpeg external-sync patch hardened:** decode-fence signal gated on
  `!result && SUCCEEDED(hr)` (was signaling on failed submissions).
  `d3d11va_transfer_data` download waits on the decode fence; upload refused
  with EINVAL under external sync. VLD exclusion, decode-submission-only and
  fence-liveness contracts documented in the patched header. Missing patch
  sources fail loudly. `check_ffmpeg_revision_current()` recovers clean
  strict-fast-forward checkouts and refuses dirty or diverged ones after an
  allowed FFMPEG_REVISION bump.
- **Tests:** `test/test_build_release.py` (77 tests: URL/path sanitization,
  template-versus-drift pins, consumed-path classification, patch idempotency,
  production refresh/prepare/main paths, shaderc marker regression,
  libplacebo ff-merge, and bidirectional compiler-launcher checks).
  `test/test_ffmpeg_patches.py` gained pristine-source comparison tests (git
  show HEAD vs working tree) and contract tests for the new patch behavior.
  Registered as `build-release-infra` in `test/meson.build`.

## 2026-12-20 (batch D review revisions) - publish order, cache key inputs, mutation-free refusals

Orchestrator review of the batch D entry below; revised on the same branch with new commits on top (nothing pushed):

- **publish-release.sh order reversed:** existing releases now upload assets FIRST (`--clobber`), then apply title/notes + `--draft=false`/`--latest` LAST, so an upload failure leaves a draft unpublished and never moves Latest prematurely. The view uses `gh release view --json isDraft --jq .isDraft`; only a genuine "release not found" takes the create path, auth/network view failures abort (previously every view failure was treated as absence, risking a duplicate create). New committed behavioral test `test/test_publish_release.py` (meson `publish-release`, mocked gh, skips without bash) proves the failure order - 27 checks pass.
- **Cache key inputs corrected:** `hashFiles('.github/workflows/release-on-merge.yml','build-release.py','rust-toolchain.toml')` - the workflow file carries the LLVM/Meson/SDK pins; MPV_VERSION removed (a version bump must not force a cold cache; ccache keys entries by content itself). The stats gate fails on zero cacheable calls / missing ccache, NOT on a cold cache - a genuinely cold first run reports cacheable calls and correctly stays green (the earlier commit title overstated this; docs/changelog wording corrected).
- **Checkout mechanism corrected:** actions/checkout removes an existing workspace's contents when .git is absent - NOT "git clean -ffdx". Fixed in the workflow comment, simulator lint, DOCS, CHANGELOG; test_release_workflow.py asserts "git clean" is gone.
- **subproject-git.py:** refusals are mutation-free (read-only `exclude_refusal()` preflight in cmd_guard AND cmd_push before guard() runs; previously cmd_guard still called guard() on refusal); exclude writes are atomic (temp sibling + os.replace); status shows non-origin push URLs for EVERY checkout labeled [own-fork]/[guarded]/[unguarded]/[unguarded] from actual origin state (push-only mirror remote skipped); shaderc SCRATCH gains p.diff.failed. Tests assert zero mutations on refusal (mirror, remote, local pull.rebase, push URL).
- **Packaging cross-batch:** test_release_workflow.py now also asserts build-release.py carries no vulkan-*.dll glob (post-integration state; the orchestrator removed Batch C's local copy so no DLL globs exist anywhere). The four pinned action SHAs are unchanged (independently verified against upstream tags). Job permissions unchanged - actions:write is for REST cache deletion, not actions/cache/save.

## 2026-12-20 (batch D) - Release workflow hardening, publish/simulator alignment, subproject-git fixes

- **Workflow** (`.github/workflows/release-on-merge.yml`): top-level
  `permissions: {}` with job-scoped grants (`contents: read` for
  preflight/windows, `contents: write` only for publish);
  `persist-credentials: false` on all four checkouts - the libplacebo
  deploy-key checkout was verified first (submodules recursive complete inside
  the checkout step, all submodule URLs public HTTPS, no later step fetches the
  private repo: build-release.py keeps an existing checkout without
  --update-subprojects and refresh_subprojects() skips libplacebo); publish
  checks out BEFORE download-artifact (checkout removes an existing
  workspace's contents when .git is absent - revised, see entry above); all
  actions pinned to full commit
  SHAs with version comments - resolved read-only via the GitHub API because
  the sandbox blocks schannel TLS for git/curl (python HTTPS works); all four
  tags (checkout v7, cache v6, upload-artifact v7, download-artifact v8) were
  lightweight and each SHA was verified to be a commit in its repo; new
  `.github/dependabot.yml` (github-actions, weekly); tag passed via
  `RELEASE_TAG` env with one tightened regex `^v[0-9A-Za-z][0-9A-Za-z._-]*$`
  in bash+pwsh+simulator (stable and -merge. tags verified accepted, junk
  rejected); job-level CC/CXX now plain `clang-cl` (build-release.py's
  prepare_environment() overrides them with the absolute ccache.exe path -
  the old job env never reached the compile rules); ccache key is
  `hashFiles()` over the workflow file, build-release.py and
  rust-toolchain.toml (MPV_VERSION excluded - revised, see entry above) with
  the
  toolchain prefix as restore-keys, save only on success (default condition),
  no pre-created CCACHE_DIR, and a stats gate that FAILS the job on missing
  ccache or 0 cacheable calls after a successful build. Verified against the
  pinned actions/cache v6 source (saveImpl.ts): an exact primary-key restore
  hit makes save a no-op and a reserve conflict only warns, so content-based
  keys cannot turn re-runs red. Aged-token comment reworded as working theory.
- **TOOLS/publish-release.sh:** notes via mktemp + EXIT trap; acceptance
  paragraph conditional on the report being attached; existing releases upload
  assets FIRST, then get `gh release edit` (title, notes, --draft=false,
  --prerelease/--latest=false for -merge. tags, --latest for stable) - revised
  order, see entry above; notes state the real policy (PRs supported, bug
  reports not processed, upstream defects go upstream). Verified with a mocked
  gh; no real publish executed.
- **TOOLS/simulate-ci.ps1:** new step 1b simulates the preflight job (tag vs
  MPV_VERSION, merge tags against the series before -merge.) and runs
  Assert-WorkflowLint on the workflow file in the clone: publish checkout must
  precede download-artifact, release-assets must land in dist, and packaging
  markers (command-shaped, scoped to the packaging sections so comments and the
  lint's own list cannot satisfy them) must match between workflow and
  simulator; packaging now copies mpv/input.conf + build-inputs.txt; no Vulkan
  DLL copy anywhere (static loader; the workflow's dead vulkan glob removed);
  sim env CC/CXX plain clang-cl. Lint anchor made unique after the tests found
  the lint's own source contained the split pattern.
- **TOOLS/subproject-git.py:** exclude_scratch refuses an unterminated
  BLOCK_START without BLOCK_END (previously dropped everything after it) and
  cmd_guard exits 1; cmd_push refuses detached HEAD before guard() mutates
  remotes/config/mirror; cmd_fetch skips the push-only mirror remote; status
  gains an other-push column surfacing non-origin push URLs for every
  checkout, labeled [own-fork]/[guarded]/[unguarded] (revised, see entry above;
  libplacebo upstream included); cmd_update checks submodule sync/update
  return codes (new first_line helper cannot crash on empty output).
- **Tests:** `test/test_release_workflow.py` (meson `release-workflow`) and
  `test/test_subproject_git.py` (meson `subproject-git`, scratch repos in temp
  with patched module globals) registered in test/meson.build. Run green
  locally: release-workflow checks, 9 scratch tests, 21 sim-lint checks
  (function extracted via PowerShell AST, four negative drift cases), 26
  publish dry-run checks (scratch script, later replaced by the committed
  test_publish_release.py - see entry above), PyYAML parse of the workflow.
  NOT run (orchestrator
  owns integrated validation): full build, meson test, mpv/acceptance, real CI
  run, real publish, full simulator run.
- **Docs:** DOCS/release-build.md aligned (-R aufkrawall/mpv-d3d12 in recovery
  recipes, aged token as working theory, new permission/cache/publish behavior,
  packaging file set without vulkan-1.dll, simulator preflight+lint); CHANGELOG
  Unreleased updated.

## 2026-12-20 - Release publish failed on an aged token; 0.2 retagged

- **Symptom:** run 50606171261 (tag `v0.42.0-d3d12-0.2`) built green in 1 h 37 m
  and then failed at `Create or update GitHub release` with
  `HTTP 403: Resource not accessible by integration` on
  `POST /repos/aufkrawall/mpv-d3d12/releases`. The run's `Set up job` banner
  reported `Contents: write`, and the workflow already declared
  `permissions: contents: write`, so this was not a missing scope and not a
  workflow regression (the workflow at the tag differs from the 0.1 tag only in
  comments and release-notes text).
- **Ruled out by probe, not by guesswork:** a `workflow_dispatch` probe
  (`POST /releases`, draft round-trip) returned 201 and deleted cleanly; a
  tag-push probe returned 201 both for a fresh tag and for
  `v0.42.0-d3d12-0.2` itself. Same repo, same install token type, fresh job.
  The only difference left is job age: the failing step ran 1 h 37 m into the
  job, the earlier successful tags published at ~1 h 10-12 m. Working theory is
  a token lifetime that a long job outlives; the fix does not depend on the
  exact bound.
- **Fix, structural:** the workflow is `preflight` -> `windows` -> `publish`.
  `publish` is a short `ubuntu-latest` job with a fresh token that downloads the
  `release-assets` artifact (`actions/upload-artifact@v7` in the build job,
  `actions/download-artifact@v8` in publish - the round-trip was verified with a
  probe run before spending a full build on it) and then
  `gh release create|upload`. The build job no longer carries `GH_TOKEN`/
  `GH_REPO` in its job-level `env:`. A failed publish is now
  `gh run rerun <run-id> --job <publish job database id>` (from
  `gh run view <run-id> --json jobs`; the number in the browser URL is not a
  valid `--job` value), with the artifact retained 30 days.

### 2026-12-20 (later) - Publish job refused by billing; 0.2 released from the artifact

- **Run 50621410633** (the re-cut tag): `Validate release tag` passed in 5 s,
  `Windows x64 clang-cl / D3D12` was green in 83 min (all 17 steps, including
  `Upload release assets`), and `Publish GitHub release` failed after 8 s with
  **zero steps and `runner_name: ""`**. That shape is a scheduling refusal, not
  a YAML bug. The check-run annotation said: "The job was not started because
  recent account payments have failed or your spending limit needs to be
  increased." The account's included Actions minutes were exhausted mid-day
  (the Windows build bills double); the answer is billing, or the monthly
  reset, not a workflow change. `gh api .../settings/billing/actions` needs the
  `user` token scope, so the annotation is the way to see it.
- **Release published anyway**, from the run's own `release-assets` artifact
  (`gh run download 50621410633 -n release-assets`) with the workflow's publish
  script: release `v0.42.0-d3d12-0.2`, Latest, not prerelease, assets
  `mpv-windows-x86_64.zip` (35 406 305 B) and `d3d12-acceptance.json`
  (704 381 B). Verified by extracting the archive and running `mpv.com
  --version`: `mpv v0.42.0-d3d12-0.2 ... libplacebo v7.388.0, FFmpeg 7cb5051`.
  The zip holds 10 entries: `mpv.exe`, `mpv.com`, `mpv-register.bat`,
  `mpv-unregister.bat`, `mpv/mpv.conf`, `mpv/input.conf`, `build-inputs.txt`,
  both licences and `THIRD-PARTY-NOTICES.md`.
- **`TOOLS/publish-release.sh`** now owns title, notes and the create-or-upload
  logic; the workflow's publish step is `bash TOOLS/publish-release.sh` after a
  sparse `TOOLS` checkout. Both paths were exercised against the real repo:
  upload into the existing 0.2 release (`--clobber`), and create for a
  throwaway tag (deleted again with `gh release delete --cleanup-tag`).
- **Run 50621410633 stays red** on purpose: its publish job never ran, and the
  release it was meant to create already exists. Do not move the tag to a new
  commit to "fix" the record - the published release is attached to
  `43f37966cf`.

### 2026-12-20 (later still) - ccache was never active; every build was cold

- **Evidence chain:** both tag runs logged `Cache not found for input keys` at
  restore, and the save step logged `[warning]Path Validation Error: Path(s)
  specified in the action for caching do(es) not exist, hence no cache is being
  saved` - a warning that leaves the job green. `CCACHE_DIR` never appeared, and
  the local `build/build.ninja` contained no `ccache` in any compile rule.
- **Root cause (corrected after source review):** the initial report blamed
  `detect_ccache().found()` returning false. Meson 1.11.2's clang-cl compiler
  classes actually hardcode an empty launcher list, so the bare prefix is
  dropped unconditionally. The absolute-path workaround remains valid because
  it survives into the compile rules. Reproduced with a trivial project and
  the real toolchain env
  (`build-release.py --print-env`): `CC="ccache clang-cl"` produced
  `command = "clang-cl" $ARGS ...` in `build.ninja` and no cache dir, while
  `CC="<abs path>\ccache.exe clang-cl"` produced
  `command = "<abs path>\ccache.exe" "clang-cl" ...` and a cache dir. So the
  fix is the absolute path, and `build-release.py` now resolves it.
- **Verified, not assumed:** `meson compile --clean` then rebuild in the *same*
  directory reported `Hits: 1 / 3` cacheable calls (the other two are dep-scan
  probes), with a correct `probe.exe`; a second build directory instead shows
  misses, because `/Fo` paths differ - that is expected, not a defect.
- **Size:** the local tree holds 6294 objects / 0.87 GiB, so the workflow's
  `CCACHE_MAXSIZE: 1G` holds a whole build. Kept as is.
- **Also (superseded workflow shape):** the workflow originally created
  `CCACHE_DIR` before restore and printed stats. Pre-creating an empty directory
  made save succeed while caching nothing, so the current workflow lets ccache
  create the directory, saves only on success, and fails on zero cacheable calls.
  The
  14 caches left by the removed upstream workflows (2.6 GB: `msys2-pkgs-*`,
  `macos-*`, `xcode-*`, `*-msvc`, `pre-commit-*`) were deleted via
  `gh api -X DELETE .../actions/caches/<id>`; `gh api` has no `-w` flag, so the
  first attempt silently deleted nothing - verify with the list endpoint, the
  usage endpoint lags.
- **Not yet seen in CI:** the account has no Actions minutes, so no run has
  exercised the fix. The next green build should show a non-zero
  `Cacheable calls` and, from the run after that, hits.


- **Also added:** `preflight` compares `github.ref_name` with `MPV_VERSION`
  (merge tags compare against the series before `-merge.`) so a mismatch fails
  in seconds instead of after a two-hour build, plus `timeout-minutes: 300` on
  the build job (platform limit 6 h, worst observed 1 h 50 m).
- **Retag:** the release did not exist, so `v0.42.0-d3d12-0.2` was moved onto
  the commit that carries the fix and pushed again; `MPV_VERSION` still reads
  `0.42.0-d3d12-0.2`, so `git describe` in the build is unchanged.
- **Note for future runs:** `gh run list` in this checkout resolves to the
  `upstream` remote (`mpv-player/mpv`) unless `-R aufkrawall/mpv-d3d12` is
  passed. The `403` from `gh api .../rulesets` on this repo means "private repo
  on a free plan", not a broken token.

## 2026-12-20 - Stable 0.42.0-d3d12-0.2 cut, runner removed, contribution model stated

- **Stable tag cut:** annotated `v0.42.0-d3d12-0.2` on `3e235299a4`
  (`release: cut 0.42.0-d3d12-0.2`), pushed by explicit refspec after the
  branch. `MPV_VERSION` bumped to `0.42.0-d3d12-0.2`, `CHANGELOG` `Unreleased`
  moved into `0.42.0-d3d12-0.2 (2026-12-20)`, `DOCS/release-build.md` stable
  reference updated.
- **Why the merge snapshot was not retitled:** the version is generated by
  `vcs_tag` in `common/meson.build` from
  `git describe --abbrev=9 --tags --dirty --match v0.*`, so the identifier is
  baked into `mpv.exe` at build time. The merge build's assets self-report
  `v0.42.0-d3d12-0.1-merge.20261219.a2b1efb9fdf1`; renaming the release or the
  tag would leave that string in every `mpv --version` and bug report. Only a
  build from a stable tag reports a stable identifier - `git describe` at
  `3e235299a4` now returns exactly `v0.42.0-d3d12-0.2`.
- **Release run 50606171261** (tag `v0.42.0-d3d12-0.2`) ran on hosted runner
  `GitHub Actions 1000002232`, job record checked with
  `gh api repos/.../actions/runs/<id>/jobs`.
- **Self-hosted runner deleted** (`gh api -X DELETE
  repos/aufkrawall/mpv-d3d12/actions/runners/22`, agent `mpv-d3d12-ci`,
  offline since 2026-12-19 07:16 UTC) and its directory
  `%USERPROFILE%\Programme\actions-runner-mpv-d3d12` (173 MB, including
  `.credentials`/`.credentials_rsaparams`) removed. No autostart entry had
  existed for a day already: no Startup shortcut (user or all-users), no
  `Run` registry value, no scheduled task, no `svc.sh` service. Reasons it
  should not come back under a requested label: it advertised
  `self-hosted, Windows, X64, windows-2025-vs2026`, so a queued tag build could
  land on the development PC whenever it was awake, making release provenance
  depend on machine state; a self-hosted runner in a public repo is also the
  documented fork-PR code-execution path. `DOCS/release-build.md` now says to
  use a distinct label and an explicit `runs-on` if a local fallback is ever
  wanted.
- **Labels created** (`os:win`, `core:meson`, `meta:feature-request`): the issue
  templates requested labels the repository did not have, so the intent was
  silently dropped. The pull-request template now points at this repository's
  `DOCS/contribute.md` and states the fork's scope instead of linking upstream
  mpv's guide.
- **Private vulnerability reporting is unavailable while private.** `PUT
  /repos/aufkrawall/mpv-d3d12/private-vulnerability-reporting` returns 404
  (`{"message":"Not Found"}`) on a private repository; GitHub only exposes the
  feature on public repos. It must be enabled in the same step as the
  visibility flip, otherwise the path `SECURITY.md` documents is dead.
- **Contribution model stated** (user decision 2026-12-20): `DOCS/contribute.md`
  gained a "Maintenance model of this fork" section and the README's
  contributing block was rewritten to match - pull requests are the supported
  path, bug reports are explicitly *not* processed ("fix it yourself via PR"),
  and feature work is accepted when it is good, naming `--frame-gen` as an area
  where a proper, clean, well-tested contribution is welcome. The Windows bug
  template gained a required acknowledgement and the issue chooser a policy link,
  so nobody invests in a report nobody will act on. Doc-only change made after
  the 0.2 tag: it cannot affect the running build, which checks out the tag's
  commit.
- **`.meson-subproject-wrap-hash.txt` noise solved without touching upstream:**
  the file is written by Meson into every wrap checkout. It is now ignored in two
  places that are ours: the user's global ignore file
  (`%USERPROFILE%\.config\git\ignore`, which had no `core.excludesFile` set, so
  the XDG default applies) and a marked block in each clone's
  `.git/info/exclude`, maintained by `guard` from a curated `SCRATCH` map
  (aom's `av1_rtcd.h`, the `ff-nvcodec-headers`/`subrandr`/`x265` shims, shaderc's
  `p.diff*`, vpl's `api/mfx*.h`, srt's extracted `srt/`, ffmpeg's
  `cuda_llvm_test-*.s`). Deliberately not a tracked `.gitignore` - that would be
  a patch against a third-party repository and is exactly what the mirrors exist
  to avoid.
- **libjxl submodule drift:** moving `libjxl-cmake` from its old base to current
  `main` (109 commits) left `third_party/brotli` at `028fb5a` (v1.2.0) and
  `third_party/sjpeg` at `94e0df6`, while the new tree records `db24a98`
  (brotli v1.2.1) and `dd4d985`. They showed as ` M` and the build would have
  compiled the stale ones. Fixed with `git submodule update --init --recursive`;
  `refresh_subprojects()` and the helper's `update` now sync submodules after any
  update *and* when the checkout is already current. Lesson: `reset --hard` on a
  superproject does not touch submodules.
- **`libsixel-cmake` was corrupt, not just noisy:** its work tree contained
  copies of git internals (`HEAD`, `config`, `index`, `info/`, `objects/`,
  `hooks/`, `description`, `FETCH_HEAD`, `packed-refs`, `shallow`) next to the
  real `.git/`. Deleted as untracked; the checkout is clean now.
- **Build inputs are now recorded** (`build-release.py`):
  `record_build_inputs()` writes `build/build-inputs.txt` with the `describe`
  name, commit and `remote.origin.url` of every real subproject checkout plus
  mpv itself, and both packaging paths (local `package()`, CI "Package Windows
  release") put it in the archive. Motivated by the pinning audit: the generated
  wraps say `revision = master`/`main` for libass, dav1d, aom, libjxl,
  spirv-cross and libplacebo is cloned from the fork's `d3d12` branch head, so a
  tag did not identify its sources. Verified by importing the module and calling
  the function (`mpv 0.42.0-d3d12-0.2-3-g5a97c55c0f-dirty`, aom-cmake showing
  `-dirty` from the build-time source patches). Effective from the next tag.
- **Old-repo remotes removed:** `oblivionevil` (both `Oblivionevil/mpvd3d12va`
  and `Oblivionevil/libplacebo`) from the mpv repository and the libplacebo
  checkout; both had push URLs, so a stray "push to..." could publish to the
  previous maintainer's repositories. Remaining: `origin` =
  `aufkrawall/mpv-d3d12` / `aufkrawall/libplacebo`, `upstream` = mpv-player /
  videolan.
- **`TOOLS/subproject-git.py` added** (2026-12-20): `status`, `fetch [name]`,
  `update [name]`, `guard`, `push [name]` for the 21 independent checkouts under
  `subprojects/`. `guard` rewrites each upstream clone's push URL to
  `subprojects/.local-forks/<name>.git` (bare, created on first push,
  `receive.shallowUpdate=true` because the wraps clone with `depth = 1`);
  `libplacebo` is exempt because it is our own fork. Verified live: `fetch
  libass` ok, `update aom-cmake` refused ("work tree is dirty"), `push libass`
  landed `cdfccf4 update .gitignore` in the mirror while `origin`'s fetch URL
  stayed `github.com/libass/libass`. Two traps this encodes: the wrap-extracted
  directories are not repositories at all (git there resolves to the mpv tree),
  and a shallow clone cannot push to a receiver that does not accept it, which
  is why a plain `git init --bare` mirror rejected the first attempt.
  `.local-forks/` sits inside the ignored `subprojects/`, so the mirrors never
  enter the repository.
- **Subproject topology, for the record:** nothing under `subprojects/` is
  tracked by the mpv repo except `subprojects/packagefiles/...`; the real
  clones (22 of them) have their own remotes and push URLs pointing at their
  upstreams, and the wrap-extracted directories are not git repos at all - `git`
  inside them resolves to the mpv repository. `libass`, `gperf` and
  `libjxl-cmake` carry one local `update .gitignore` commit each (authored
  2026-12-20, not from upstream); they are inert but they mean those checkouts
  are not pristine.
- **Still open before publication:** flip `aufkrawall/libplacebo` public (LGPL
  corresponding source and the `THIRD-PARTY-NOTICES.md` claim both depend on
  it), enable private vulnerability reporting at the flip, and work through the
  README's Validation status list on real hardware.

## 2026-12-19 - Pre-publication doc pass: claims, routing, release notes

Pre-public-release review of the repo's public surface. No code touched and no
build needed: every item below is text or config that the binary never embeds
(`etc/mpv-d3d12.conf` is copied into the zip at packaging time, nothing
references it from `meson.build`).

- **Verified against the API, not the notes:** the release job runs on a
  GitHub-HOSTED image. `gh api repos/.../actions/runs/<id>/jobs` for run
  50501798421 reports `runner_group_name: "GitHub Actions"`,
  `runner_name: "GitHub Actions 1000002229"`, label
  `windows-2025-vs2026`. README, CHANGELOG and two workflow comments called it
  self-hosted; all are corrected. Consequence: tag builds work for anyone with
  Actions minutes, and only the private-libplacebo deploy key blocks a fork
  from running the workflow.
- **Branch base stated honestly.** `d3d12` sits on mpv master `3138fc8eea`
  (2026-11-03); `master` is 288 commits ahead. 28 files are touched on both
  sides, `video/out/vo_gpu_next.c` most of all (34 fork commits vs 41 upstream).
  README and `DOCS/release-build.md` no longer claim a current rebase; a rebase
  is recorded as pending. Not attempted here - it needs a full rebuild and the
  hardware matrix.
- **`etc/mpv-d3d12.conf` peak-detect comment was stale.** It described the
  synchronous readback removed with the pre-deband histogram (13-19 ms/frame,
  "tracked open issue"). Current design records the histogram in PRE and POST
  polls it without blocking, so the comment now says that and gives the real
  reason for keeping `allow-delayed-peak-detect=no` (dropped unread histograms
  -> stale peak on transitions).
- **Feature list no longer claims completeness.** `--frame-gen` and 11
  relatives exist in the binary and the man page but were absent from the
  README while it called its lists "the complete delta". Reworded to a
  user-facing delta plus a pointer to the man page; FG still gets no feature
  bullet.
- **New Validation status section** in the README: what CI (unit tests + WARP
  matrix) actually covers versus what the topic pages mark pending - pause
  refresh on a physical panel, temporal-native deinterlacing and playback
  acceptance, zero-copy d3d11va long-run/seeks/HDR, HDR peak limits, and
  `perfprofiling`.
- **Reporting moved off upstream.** `SECURITY.md` reports through this repo's
  private vulnerability reporting instead of upstream's team, and the Linux,
  macOS and other-platform issue templates are gone; the surviving templates
  and `config.yml` link this fork's releases and options docs. Fork users
  landing in `mpv-player/mpv` was the failure mode this closes.
- **Release body rewritten** in the tag workflow: coverage, how to run, shipped
  config, requirements, unsigned warning, where changes and pending validation
  live.
- **Still open before the flip** (tracked, not done): make `aufkrawall/libplacebo`
  public and then drop the `ssh-key`/`LIBPLACEBO_DEPLOY_KEY` step;
  enable GitHub private vulnerability reporting on both repos; cut a new
  stable tag from the tip - the current `Latest` release
  (`v0.42.0-d3d12-0.1`) is 24 commits behind and predates the wheel bindings,
  the Shift+L fix, `deinterlace=auto` and the VRR EDID gate; decide whether the
  31 `Co-Authored-By: Mistral Vibe`/`Claude` trailers stay in published history.

## 2026-12-19 - Shipped config truthfulness, VRR auto gated on EDID, deint release

Following a review of the shipped `etc/mpv-d3d12.conf`, four things landed and
two were deliberately rejected.

Landed:

- **`swapchain-depth=6` comment corrected.** The comment still described a
  depth-2 swapchain; `video/out/d3d12/context.c` derives
  `buffer_count = depth + 1` and `max_frame_latency = depth`, so it is 7
  buffers / 6 queued frames (~100 ms at 60 Hz). The value itself is deliberate
  (`ed575b59e7`, user-observed stabilization), only the text was stale. The
  stale `#d3d11va-zero-copy=yes` hint is gone (that option is `--gpu-api=d3d11`
  only).
- **`--d3d12-vrr=auto` now requires an EDID-stated VRR range**
  (`vrr_floor > 0` in `mp_d3d12_vrr_target()`). Without it, the only evidence
  that the panel follows a declared rate arrives after up to 3 s of genuine
  tearing, once per display/focus signature. `yes` is the override; the refusal
  logs once. `test_auto_requires_stated_range` covers it, and the
  `d3d12-vrr-auto-engage` acceptance case became
  `d3d12-vrr-auto-stated-range-gate` (accepts the refusal outcome).
- **`--deinterlace=auto` release hysteresis** (`filters/deint_auto.c`,
  `MP_DEINT_AUTO_RELEASE_FRAMES = 120`, `test/deinterlace-auto`). Insertion
  stays immediate; release only after 120 consecutive unflagged frames. The old
  `interlaced || sub.filter` condition kept the filter for the whole format, so
  one misflagged frame locked a stream into field-rate output.

Rejected after verification:

- **Stream-level field-order hint:** `AVCodecParameters.field_order` is set
  only by the AviSynth demuxer and `avctx->field_order` only by canopus in this
  FFmpeg, so the hint has no signal for real misflagged streams. The codec-level
  `AV_FRAME_FLAG_INTERLACED` setters already cover h264/hevc/mpeg12/vc1/prores/
  dv/mjpeg/ffv1 (see `deinterlacing.md`).
- **Pixel comb detector (not landed):** the readback path exists
  (`pl_buf_read`/`pl_tex_download` are implemented in
  `subprojects/libplacebo/src/d3d12/gpu_tex.c`), and the design would be a
  small stats pass dispatched on the filter's private libplacebo context with
  the existing `pl_d3d12_fence` pattern, consumed a frame or two later, latched
  per shot. It is not landed because its false-positive rate on grain and fine
  detail can only be validated with real interlaced clips, and automated
  playback runs are forbidden for agents. Enabling it in the shipped config
  without that validation would make an unverified quality trade the default.
  IVTC for telecined film is a separate shader feature and is not in libplacebo.

Follow-ups: `swapchain-depth` deserves a fresh 2-vs-6 A/B now that the vd-queue
pre-render cache exists; `llm-wiki/deinterlacing.md` carries the detector plan.

Addendum (same day) - shipped input bindings and the font provider:

- `etc/input-d3d12.conf` now ships as `mpv\input.conf` in release archives
  (wheel = volume, `test/test_shipped_input.py` guards it). Packaging lives in
  two places and must stay in sync: `build-release.py`'s local zip and the
  `Package Windows release` step of `.github/workflows/release-on-merge.yml`,
  which packages its own archive.
- Corrected a false claim in the shipped config and `display-color.md`: there is
  no built-in Shift+L binding for `--video-range-conversion`; the only
  occurrence is a commented `etc/input.conf` example. Verified by grepping the
  tree - `input/` and `player/` contain no such binding.
- libass in this build: DirectWrite + GDI fallback, **no fontconfig**
  (`CONFIG_DIRECTWRITE 1`, no `CONFIG_FONTCONFIG`; meson reports
  `fontconfig : NO`), HarfBuzz 13.0.1 / FriBidi 1.0.16 / libunibreak 6.1 linked
  as mandatory deps. `fonts.conf` is inert; `mpv\fonts\`, `--sub-fonts-dir` and
  `subfont.ttf` do work (libass loads them provider-independently,
  `ass_fontselect.c` `path_default` fallback + `load_fonts_from_dir`), and
  `--sub-font-provider=fontconfig` cannot be satisfied. Earlier notes claiming
  the fonts dir and `subfont.ttf` were inert with DirectWrite were wrong.
- Verification note: `mpv --list-options` exits before config files load, so a
  `--include=<conf> --list-options` check proves nothing. The real headless
  check is `mpv.com --no-config --include=<conf> --vo=null --ao=null
  --idle=yes --terminal=yes` plus grepping the log for `Error parsing`; a
  deliberately broken config must fail that control.

## 2026-12-19 - Shipped mpv.conf: probe-selected context, deinterlacing on

`etc/mpv-d3d12.conf` no longer pins `gpu-context=d3d12` or
`video-range-conversion=no`, no longer carries the commented Vulkan/D3D11
experiment options, and now ships `deinterlace=auto`.

- Verified in source that `gpu-api=d3d12` alone selects the context:
  `video/out/gpu/context.c:ra_ctx_create` sets `opts.probing` when
  `gpu-context` is unset, and its `explicit_only` gate lets a context through
  when the same API is named in `gpu-api`. `ra_ctx_d3d12`
  (`video/out/d3d12/context.c`, `.type = .name = "d3d12"`,
  `explicit_only = true`) is then the only API-eligible context, so dropping
  the explicit name cannot fall back to Vulkan or OpenGL. The one difference
  is diagnostic: a probing context calls `mppl_log_set_probing(true)`
  (`video/out/placebo/utils.c`), which downgrades libplacebo err/warn to
  info - an explicit `--gpu-context=d3d12` stays the way to get full
  device/adapter init messages.
- `--deinterlace=auto` is compiled-default `no` (`options/options.c`);
  `filters/f_auto_filters.c:deint_process` inserts `d3d12vpp` only when
  `MP_IMGFIELD_INTERLACED` is set, so progressive content is untouched. A
  flagged frame whose `d3d12vpp` creation fails marks the chain failed
  ("refusing a CPU download") instead of falling back to CPU bwdif.
- Not verified: real interlaced playback with the shipped config (user-run),
  and the up-to-3 s tear-present window `d3d12-vrr=auto` can produce on a
  non-VRR display before its estimator rejects the managed path.
- Follow-up candidate: `swapchain-depth=6` ships while its comment still
  describes "depth-2 swapchain (2 buffers, latency 1)" - the context builds
  `buffer_count = latency + 1 = 7` with `max_frame_latency = 6`
  (`video/out/d3d12/context.c`), so the comment is stale and the latency
  tradeoff was never re-measured.

## 2026-12-19 - d3d11va interop: 8K read path and fences measured, handle bugs fixed

User report: intermittent purple/chroma flashes with `--hwdec=d3d11va` on
`testvideo/8k60fpshdr.mp4` (AV1 10-bit 8K60 HDR) that do not appear with
`--hwdec=d3d12va`. Isolated with standalone probes instead of mpv runs:

- `temp/d3d11va-view-probe.c`: decodes the real file with libavcodec +
  d3d11va using the interop's exact surface flags, opens each surface on D3D12
  and compares the array-slice subresource plane-by-plane with a D3D11 staging
  readback. Luma **and** chroma hashes match on every frame across the 20-slice
  pool, so the shared-handle read path does not corrupt content - including the
  common "open the surface while the decoder is already writing other
  surfaces" ordering.
- `temp/fence-semantics.c`: proves both directions of the fence protocol are
  GPU-ordered on this driver (decode-fence signal only visible after the queued
  D3D11 work; a D3D11 wait really blocks behind D3D12 render work).
- Measured the real decode surface metadata (previously inferred from a probe
  texture): P010 7680x**4352** (padded) with chroma 3840x2176, opened with
  `ALLOW_SIMULTANEOUS_ACCESS` and no `DENY_SHADER_RESOURCE`; D3D12 still
  validates resource states for it, so libplacebo's transitions are legitimate
  and a proposed "skip transitions for simultaneous-access textures" change was
  measured and rejected. D3D12VA surfaces are unpadded, which is why the
  padding only affects the d3d11va path (and why wrapping the texture dims, as
  the mapper does, is required).
- Fixed two real handle bugs found on the way: the legacy `GetSharedHandle`
  fallback handle was closed although it is owned by the resource, and the
  uncached open path leaked one `ID3D12Resource` reference per call.
- Added rate-limited "decode fence not signaled at map" logging to the interop
  mapper (parity with the d3d12va mapper) plus libplacebo hardening: a sampled
  texture without an SRV now fails the binding with an error instead of
  sampling a stale descriptor slot, and a dropped pass is logged.
- Root cause of the reported flashes is **not** localized; the wiki records
  what was ruled out and the two diagnostics that separate the remaining
  candidates (`--hwdec=d3d11va-copy`, and the new fence-behind log line).

## 2026-12-19 - Zero-copy d3d11va interop for the D3D12 renderer (Route B)

- Implemented `--hwdec=d3d11va` zero-copy on the D3D12 renderer: native D3D11
  decode device on the renderer's adapter (LUID), legacy DXGI shared decode
  surfaces opened on the D3D12 device, two shared fences with per-frame /
  per-surface values mirroring the D3D12VA sync protocol. Details, invariants
  and failure modes: [../d3d11va-interop.md](../d3d11va-interop.md).
- FFmpeg external-sync patch applied via `prepare_ffmpeg_d3d11va_sync()`
  (build-release.py) to the local `subprojects/ffmpeg` working tree (uncommitted
  there, like the existing d3d12va patches); drift tests added to
  `test/test_ffmpeg_patches.py` (9 tests pass).
- `vf_d3d11vpp.c` now waits/signals the same fences around its Blt (guarded on
  `HAVE_D3D11VA_D3D12`) so auto-inserted hardware deinterlacing of d3d11va
  frames stays zero-copy instead of producing un-mappable frames.
- `--hwdec=auto` probe order now lists `d3d12va` before `d3d11va`
  (vd_lavc.c) so auto keeps preferring D3D12VA on the D3D12 renderer; explicit
  `--hwdec-interop=d3d11va` loads all same-named drivers (hwdec.c loop fix).
- Verification: all changed/new TUs compile with the exact clang-cl commands
  extracted from build/build.ninja (feature ON and OFF). Committed locally on
  `d3d12` (4 commits, not pushed).
- **Build succeeded** (user-run, 2026-12-19 13:37, after the meson fix below):
  feature check `has member "sync_decode_fence_handle" : YES`, `d3d11va-d3d12`
  enabled, `build/config.h` defines `HAVE_D3D11VA_D3D12 1`, link of mpv.exe
  completed with no failures. `build/mpv.com --no-config --version` reports
  `mpv v0.42.0-d3d12-0.1-11-g44d191a5f` (the committed HEAD); `--hwdec=help`,
  `--gpu-api=help`, `--gpu-context=help` all list the expected values.
  Runtime playback validation is still pending (manual).
- Build log analysis (user-run build): the only fatal error was
  `meson.build:1529: ERROR: Dependencies must be external dependencies` -
  `cc.has_member(..., dependencies: libavutil)` rejects internal subproject
  deps. Fixed by passing `include_directories: include_directories('subprojects/ffmpeg')`
  instead (the patched header only includes d3d11.h/stdint.h). The zimg /
  libsixel "CMake subproject ... no CMakeLists.txt" messages are pre-existing
  broken cmake-shim checkouts (wrong content checked out) and non-fatal:
  meson disables those optional deps and the previous build.ninja has no
  zimg/libsixel targets either.
- Sandbox root cause (user asked for project changes so builds work sandboxed):
  the denials are Windows ACLs, not shim rules - `icacls` on wrap-extracted
  dirs (subprojects/lcms2-2.19.1, zlib-1.3.2, win-iconv-0.0.9, ...) returns
  "Zugriff verweigert" even for reading the ACL, while the parent
  `subprojects/` grants `CodexSandboxUsers:(I)(OI)(CI)(M)` inheritably and
  `subprojects/ffmpeg`/`amf-headers` are readable. So the harness (rusty-route)
  quarantines downloaded/extracted dependency content from the sandbox user
  via explicit ACLs; allowlisted native tools (git/ls/head/cat/grep) run as
  the real user and bypass it. No project script sets these ACLs (grepped for
  icacls - nothing), and circumventing them would be sandbox escape, so full
  builds need Unconfined mode or a user-run command. Documented in AGENTS.md.

## 2026-12-19 - Fixed: d3d11va surface pool did not count the decoder queue

- User report: with the shipped `mpv.conf` (which sets `video-sync=display-resample`,
  `interpolation`, `tscale=sphinx`, `correct-downscaling`, `scale=ewa_lanczos`
  and `vd-queue-enable=yes` + `vd-queue-max-samples=8`), d3d11va "breaks" and
  falls back to software, looking like a window-resize/stall problem.
- Reproduced with plain playback, no resizes at all: at `00:00:00`, three
  `Static surface pool size exceeded` in a row, then
  `Attempting next decoding method after failure of mpeg2video-d3d11va` and
  `Using software decoding`. Pool was 16 surfaces (3 codec + 14 player, VO
  frame refs 11) while the pipeline can hold codec 3 + VO 11 + decoder queue 8.
- Root cause (upstream `hwdec_get_extra_frames`, not the interop): `auto` pool
  sizing counted `vo_get_num_frame_refs()` plus a fixed
  `HWDEC_EXTRA_INFLIGHT_FRAMES = 3`, and never the frames the decoder queue can
  hold. `--vd-queue-max-samples=8` alone exceeds that margin, so the pool is
  exhausted as soon as the queue fills - at startup, since the queue is filled
  as fast as the decoder can produce. FFmpeg's `d3d11va_pool_alloc` turns that
  into a fatal decode error, and `--hwdec-software-fallback` (3 here) then
  permanently drops to software. The shipped config comment already assumed the
  queue was "bounded by ... the surface pool"; it was not.
- Fix: `filters/f_decoder_wrapper.c` derives
  `queue_extra_hw_frames()` from the queue options (`min(max_samples, 32)`) and
  adds it to the existing `VDCTRL_SET_EXTRA_HW_FRAMES` hint, so the pool is
  sized for codec + VO refs + queue; refreshed on queue option changes so a
  later decoder reinit picks it up. `vd_lavc` logs the queue contribution in the
  pool line ("... VO frame refs 11, decoder queue 8").
- A/B verified on the RTX 5070 with the shipped config and plain 10 s playback:
  before = pool 16 + 4 failure lines + software fallback; after = pool 24, zero
  failure lines, hardware throughout. `--hwdec=auto` still selects d3d12va.
- Known remaining gap (documented, separate bug): `vf_d3d11vpp`'s temporal
  references are still not counted for d3d11va fixed pools (only the D3D12VA
  path reserves `2 * MP_D3D12_DEINT_MAX_REFS`); with `--deinterlace` on a fixed
  pool, raise `--hwdec-extra-frames` if exhaustion appears.

## 2026-12-19 - d3d11va interop: NT handles via SHARED|NTHANDLE, per-surface cache

- Re-verified the "NVIDIA rejects NTHANDLE for every combination" finding with
  a wider matrix (temp/texflags-matrix.c, temp/share-cost.c): the rejection is
  flag-combination specific, not format specific - `NTHANDLE` alone fails for
  plain BGRA render targets too, `NTHANDLE|KEYEDMUTEX` creates/shares/opens but
  dies at `DecoderBeginFrame` (0x80070057), and **`SHARED|NTHANDLE` (0x802)
  decodes and yields a real NT handle**. So NT handles were available all
  along; the earlier note's reasoning was wrong even though its fix worked.
- Bigger find: `ID3D12Device::OpenSharedHandle` costs 180-290 us of synchronous
  CPU time per call (resolution independent; 294 us idle vs 288 us with the
  copy queue saturated, so it does not wait for the GPU). The mapper opened the
  handle on *every* map: measured in situ, 1200 opens for 600 frames =
  258 ms of render-thread time. Opening once per pool surface costs 0.48 us.
- Change in `video/out/d3d12/hwdec_d3d11va.c`: `probe_share_flags()` picks
  `SHARED|NTHANDLE` when a 64x64 NV12 DEC|SRV probe texture creates (the same
  failure mode the decoder would hit), falling back to plain `SHARED`;
  `create_shared_handle()` prefers `IDXGIResource1::CreateSharedHandle` and
  falls back to `GetSharedHandle`; `struct cached_surface` + `cache_open()`
  cache the opened resource per (texture, array slice), AddRef'ing the texture
  so pointer identity is safe, and flushing on frames-context change/uninit.
  Teardown logs "N shared-handle opens for M cached surfaces" at verbose.
- Verified on the RTX 5070 (driver 621.47): 600 frames -> 5 opens / 5 surfaces
  (was 1200), two-file playlist -> 10 opens / 5 surfaces (flush path), a
  screenshot through the real D3D12 renderer is byte-identical to the previous
  build (md5 7dc836d0904c2acc277013d0fa170b37), d3d11vpp deinterlacing still
  zero-copy, `--gpu-debug=yes` clean, `--hwdec=auto` still prefers d3d12va.
- Also corrected: interlaced MPEG-2 needs `--hwdec-codecs=all` (mpeg2video is
  not on mpv's hwdec whitelist), so the earlier "deinterlace=auto proves the
  zero-copy vpp path" claim only holds with that flag.
- Details in [../d3d11va-interop.md](../d3d11va-interop.md).

## 2026-12-19 - d3d11va interop fix: legacy shared handles (NVIDIA rejects NTHANDLE)

- User report: `--hwdec=d3d11va` on the D3D12 renderer fell back to software
  decoding. Reproduced with their 4K120 AV1 file: the interop driver initialized
  fine ("External d3d11va sync fences opened") but FFmpeg's frames-init
  `CreateTexture2D` failed with E_INVALIDARG (0x80070057) -> software fallback.
- Root cause (standalone flag-matrix test on the RTX 5070): NVIDIA's D3D11
  runtime rejects `D3D11_RESOURCE_MISC_SHARED_NTHANDLE` with E_INVALIDARG for
  every bind/format/array combination. (Superseded by the entry above: the
  rejection is flag-combination specific, and `SHARED|NTHANDLE` works.)
  Legacy `D3D11_RESOURCE_MISC_SHARED`
  works, and D3D12 `OpenSharedHandle` accepts its handle (opened resource gets
  ALLOW_SIMULTANEOUS_ACCESS, plane SRVs OK). Fences were never the problem.
- Fix: `video/out/d3d12/hwdec_d3d11va.c` now sets device MiscFlags
  `D3D11_RESOURCE_MISC_SHARED` and uses `IDXGIResource::GetSharedHandle` in the
  mapper. Rebuilt and verified: 4K120 AV1 hardware decoding (600-frame run
  clean), interlaced MPEG-2 + `--deinterlace=auto` hardware decoding with
  d3d11vpp active, `--gpu-debug=yes` run without D3D12 errors, `--hwdec=auto`
  prefers d3d12va. Details in [../d3d11va-interop.md](../d3d11va-interop.md).

## 2026-12-19 - Frame generation kept out of the README until it is satisfactory

- The README no longer lists `--frame-gen`, the `pl_synth_*` API, the
  `frame-gen-*` properties, the `TOOLS/fg-*` helpers or the `fg_governor`/
  `fg_model` tests: the feature is still being worked on and is not presented
  as an improvement. Do not add it back to the README without a user request.
- Nothing was removed from the code or from the reference material: the options
  are still in `DOCS/man/options.rst`, the properties in `DOCS/man/input.rst`,
  the diagnostics in `DOCS/d3d12.md`, the tests in `test/meson.build`, and the
  RIFE attribution in `THIRD-PARTY-NOTICES.md`.

## 2026-12-19 - Documentation truth pass: documented defaults, properties, interface changes

- Audited every fork-only option's documented default against
  `build/mpv.exe --no-config --list-options`. `DOCS/man/options.rst` carried
  the shipped values instead of the compiled ones: `video-start-prefill`
  (`auto` vs `no`), `--video-start-prefill-wait` (0.25 vs 0), `perfprofiling`
  (`yes` vs `no`), `hdr-peak-rise-rate`/`-fall-rate` (25/10 vs 0/0) and
  `hdr-scene-cut-spatial` (0.35 vs 0). The code was already right and gated by
  `VANILLA_DEFAULT_EXPECTED` in `TOOLS/d3d12-acceptance.py`; only the prose and
  `llm-wiki/hdr-tonemapping.md`'s "compiled-in defaults" table were stale.
- `--d3d12-dxil` was documented as a working SM 6.0/DXIL path, but
  `pl_d3d12_pass_create` rejects it with an explicit error (the DXIL evaluation
  was rejected in `frame-generation.md`). It is now documented as a reserved
  flag; the README no longer lists it as a feature.
- Documented the five `frame-gen-*` properties and `display-vrr-active` in
  `DOCS/man/input.rst` (none were documented; `display-vrr-active` is available
  only while VRR is engaged and then always `true`), and completed
  `DOCS/interface-changes/d3d12-backend.txt` with every added option and both
  property groups.
- New rule in `AGENTS.md`: documentation states the compiled default, never the
  shipped `mpv.conf` value - `etc/mpv-d3d12.conf` plus the "Shipped defaults"
  list in `DOCS/d3d12.md` are the only places that document shipped values.
- Added `test/test_doc_defaults.py` (`meson test doc-defaults`) and the
  remaining 23 fork options in `VANILLA_DEFAULT_EXPECTED`, so both the compiled
  defaults and the values documented for them are gated. The test skips claims
  it cannot parse but fails when fewer than eight are found, so a rewording
  cannot silently turn it into a no-op; it reported the six stale entries on
  the previous man page and nothing on the corrected one.

## 2026-12-18 - Release archive layout: mpv\mpv.conf subfolder; shipped defaults dither-depth=auto, d3d12-vrr=auto

- Release archives now ship etc/mpv-d3d12.conf as `mpv\mpv.conf` (an "mpv"
  subfolder next to mpv.exe) instead of `mpv.conf` at the archive root.
  Verified in the mpv source (options/path.c config_dirs[] +
  osdep/path-win.c mp_get_platform_path_win): Windows config layers are
  home (%APPDATA%\mpv) > old_home > osxbundle > exe_dir (<exedir>\mpv.conf)
  > global (<exedir>\mpv) - so the subfolder file is still auto-loaded, as
  the lowest-priority "global" layer; the subfolder also mirrors
  %APPDATA%\mpv for manual install as user config.
- Shipped defaults changed: `dither-depth=10` -> `auto`, `d3d12-vrr=no` ->
  `auto` (compiled-in defaults untouched, still vanilla master;
  SHIPPED_DEFAULT_EXPECTED updated in sync - the VANILLA_DEFAULT_EXPECTED
  sentinel keeps d3d12-vrr=no / dither-depth=auto as compiled-in values).
  All VRR/dither acceptance cases pass those options explicitly, so no case
  depended on the old shipped values. Packaging updated in the tag workflow,
  build-release.py (zip loop now recurses via rglob + relative arcnames -
  the old iterdir() loop would have dropped the subfolder), and
  TOOLS/simulate-ci.ps1. No rebuild/acceptance run per user request; on
  real VRR hardware, re-validate any case that implicitly relied on shipped
  d3d12-vrr=no (auto engages managed VRR when the display verifies).

## 2026-12-18 - Local CI simulator (TOOLS/simulate-ci.ps1); session anti-patterns recorded

- `TOOLS/simulate-ci.ps1` replicates the tag workflow against a fresh shallow
  clone: clone -> tool provisioning -> `build-release.py --no-package` ->
  `meson test -C build -t 2` -> WARP acceptance (workflow flags) -> packaging
  zip. Skips only `gh release` and actions/cache. Run it before pushing future
  tags instead of debugging remotely for hours. Validated end-to-end against
  tag v0.42.0-d3d12-0.1 (reference remote run 50300408452): fresh-clone build
  PASS, tests Ok 392 + 1 allowlisted local-only deviation (CI: Ok 392 /
  Fail 0), WARP acceptance 70/70 PASS with zero-copy checks OK, packaging zip
  35,388,253 bytes vs the CI release asset's 35,387,888 bytes.
- Sim bring-up bugs fixed (do not reintroduce): launch with `pwsh`, not
  `powershell` (5.1 rejects `#requires -Version 7`); prepend
  `C:\Program Files\LLVM\bin` before compiler pin checks; put BOTH the nasm
  and ccache dirs on PATH for all phases - CI gets them via winget
  GITHUB_PATH persistence, and `meson test` rebuilds ~618 test targets and
  invokes bare `"nasm"` (CreateProcess failed without it on PATH).
- Test-phase false failure found and fixed: fontconfig:pytest runs locally
  (stale pytest.EXE in the Python314 user-scripts dir; no Python 3.14
  interpreter installed - `py -0p` lists only 3.15) but CI runners have no
  pytest ("Program pytest found: NO" in the CI build log) and skip it.
  Remote run 50300408452 was Ok 392 / Fail 0 while the local sim was
  Ok 392 / Fail 1 - all 392 other tests identical. The simulator now
  allowlists known-local-only tests (-KnownLocalOnlyTests, default
  fontconfig:pytest) and fails hard on anything unexpected.
- Session anti-patterns now recorded in AGENTS.md "Critical workflow":
  read the wiki before CI work; verify the runner via the jobs API before
  touching runner infrastructure (windows-2025-vs2026 is GitHub-hosted; a
  self-hosted runner detour cost hours); match process IDs in background
  completion notifications (a delayed notification from an older process
  caused a false alarm); poll durable phase log files, not the rotating
  stdout buffer; wrap `gh` calls in `timeout` and save large logs once.
- Remaining dependency-drift risk (same class as the Vulkan-Headers break):
  wraps still tracking upstream default branches - aom-cmake `main`
  (local 4f8be91496f7638f5818b886757feb9b5a71cd0a), spirv-cross `main`
  (9c3c8e2cefdd8194b193bb8ed2fdff4d5527e382), libjxl-cmake `main`
  (e8ff09762481785938d8e4e01333ed3917571161), dav1d `master`
  (54706fc6bc0cdecab7e9593974a4039cc038fca7), libass `master`
  (f9fd3d20dff1cd84b7c74c8ae7f79711ad7736fa) - plus clone_if_missing repos
  shaderc (4cc3991261e3f4ba0bcf04887d163ee827e41bc6), x265
  (419182243fb2e2dfbe91dfc45a51778cf704f849), subrandr
  (f2d74d8596bba07a82bfc0f389cd562ac8d71a00). Local HEADs above are the
  verified-good pins if preemptive pinning is wanted.

## 2026-12-18 - CI release run broke on Vulkan-Headers v1.4.372; vulkan-loader wrap pinned

- Release run 50293279823 (tag `v0.42.0-d3d12-0.1`) FAILED compiling FFmpeg's
  `libavutil/hwcontext_vulkan.c`: `VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME`
  undeclared (line 702); the `VulkanOptExtension[]` "incomplete type" sizeof
  errors all cascade from that one missing macro.
- Root cause: the `vulkan-loader.wrap` template in `build-release.py`
  (`WRAP_FILES`) tracked `main`. `UPDATE_DEPS=ON` (set by the generated
  `subprojects/vulkan/meson.build`) makes the Vulkan-Loader CMake build run
  `scripts/update_deps.py`, which installs Vulkan-Headers at the commit pinned
  in the checkout's own `scripts/known_good.json`. The local checkout
  `0683024` pins Vulkan-Headers `v1.4.358` (macro still present in
  `vulkan_beta.h`); current `main` pins `v1.4.372`, where the macro was
  removed from both `vulkan_beta.h` and `vulkan_core.h` (verified against the
  v1.4.372 tag). Meson skips re-downloading an existing subproject while the
  wrap hash is unchanged, so local builds never see new `main`; CI clones
  fresh on every run and does.
- Fix: `revision = 06830240f7a70599053f47b5f10af543e8c3daf6` in the
  `vulkan-loader.wrap` template. Wraps live under the gitignored
  `subprojects/`, so the `WRAP_FILES` template is the only source of truth;
  `ffmpeg.wrap` already proves hash-pinned revisions work with `depth = 1`.
- All other `main`-tracking wraps (spirv-cross, libjxl, aom, dav1d, libass,
  x265, shaderc) compiled cleanly in the same CI run (0 failures) - they
  remain a drift risk of the same class; pin on breakage or preemptively.
- Housekeeping: the self-hosted `mpv-d3d12-ci` fallback registration (see
  2026-12-17 entry) was deleted and re-created during runner diagnosis; same
  name/label/directory and Startup autostart, new runner id, currently
  offline. The release workflow itself runs on the GitHub-hosted image.

## 2026-12-17 - Stable release v0.42.0-d3d12-0.1 cut; CI fixed for private libplacebo

- Release prep on `d3d12`: `MPV_VERSION` = `0.42.0-d3d12-0.1` (aligned with
  the tag), CHANGELOG `Unreleased` moved into `0.42.0-d3d12-0.1 (2026-12-17)`;
  commits `ef4ca8d9d5` (workflow) + `06eb79ff69` (release prep), tag
  `v0.42.0-d3d12-0.1` (lightweight, pushed by explicit refspec only).
- Workflow `windows-release-on-tag` fixes: private `aufkrawall/libplacebo`
  checkout via read-only deploy key (Actions secret `LIBPLACEBO_DEPLOY_KEY`,
  deploy key "mpv-d3d12 CI read-only" on the libplacebo repo; SSH access
  verified with `git ls-remote`); `git --global` redirected to runner-local
  `GIT_CONFIG_GLOBAL`; only `-merge.` tags are prereleases now (previously
  any tag containing `-`, which would have made the stable tag a prerelease).
- `runs-on: windows-2025-vs2026` resolves to a GitHub-HOSTED image (job
  picked runner "GitHub Actions 1000002213"), not a self-hosted one; a
  self-hosted runner `mpv-d3d12-ci` (same label, interactive, autostart
  shortcut in the Startup folder, dir
  `%USERPROFILE%\Programme\actions-runner-mpv-d3d12`) is registered as
  fallback. To force self-hosted:
  `runs-on: [self-hosted, windows-2025-vs2026]`. Private-repo GitHub-hosted
  runs bill Actions minutes (Windows 2x); the vanilla upstream matrix from
  master pushes bills too (macOS 10x) — keep in mind before pushing master.
- Release run 50137847723 (GitHub-hosted, Meson 1.12.1) FAILED at
  `meson subprojects download aom-cmake`: post-clone validation requires
  meson.build unless the wrap declares `method = cmake`; aom-cmake.wrap
  lacked it (vulkan-loader.wrap already had it). Fixed in build-release.py;
  reproduced and verified with a scratch wrap-git repo on Meson 1.12.1
  (exact error without the key, clean download with it); local Meson
  1.11.2 unchanged ("Already downloaded"). Note: on an EXISTING tree the
  1.11.2 download command reports "Already downloaded" without validating,
  which is why local full builds never exposed this. Tag moved to the fix
  before any release existed; new CI run pending. Afterwards: polish
  release title/notes, verify assets + "latest". Still pending:
  Oblivionevil collaborator invitations, visibility flip (explicit
  request only).
- Second CI failure (run 50142673949) after the LLVM pin worked (CI log
  confirms clang 22.1.8): harfbuzz 13.0.1 failed because meson 1.12.1 emits
  `/clang:-std=c++11` for `cpp_std=c++11` subprojects (local meson 1.11.2
  clamps to `/std:c++14`, with a later `/std:c++17` winning), and the VS 18
  STL 14.52 rejects C++11 mode. Fixed by pinning CI `meson==1.11.2`. If
  meson is ever upgraded, raise the affected subprojects' `cpp_std`
  (e.g. `-Dharfbuzz:cpp_std=c++17`) instead. The earlier local repros had
  exonerated meson 1.12.1 for the atomics issue because they did not
  exercise the cpp_std=c++11 mapping.

## 2026-12-17 - Purged RIFE/fixture binaries from history

- `rife425.fgm` + `rife425.safetensors` (2 x 21.6 MiB, tracked at repo root)
  and `fx512.bin` + `fx512s05.bin` (2 x 9 MiB, tracked in early history) were
  removed from all refs with a bounded git filter-repo pass
  (`^refs/remotes/upstream/master` boundary, `--prune-empty never`); ~61 MiB
  of binary blobs gone from history. Local copies kept untracked
  (`.gitignore`: `/rife*.fgm`, `/rife*.safetensors`); model source and MIT
  attribution in THIRD-PARTY-NOTICES.md; README notes weights are not bundled.
- All descendant SHAs changed again; wiki doc references remapped via the
  fresh `.git/filter-repo/commit-map`. d3d12 force-pushed; tags/backup
  rewritten locally, never pushed.
- Tooling note: filter-repo re-runs merge with an existing `.git/filter-repo`
  (already_ran incremental mode), which pollutes the commit-map with stale
  entries — always wipe `.git/filter-repo` before re-running to get a
  trustworthy map (verified by deterministic re-run: identical output HEAD).

## 2026-12-17 - GitHub repos recreated standalone; mpv repo renamed to mpv-d3d12

- To remove the "forked from Oblivionevil/..." note (self-service detach is
  blocked for private repos), both repos were deleted via the web UI and
  recreated as standalone repositories: `aufkrawall/libplacebo` (same name)
  and `aufkrawall/mpv-d3d12` (renamed from `mpvd3d12va`).
- All branches pushed with identical SHAs (mpv d3d12 `1ab22dd9fe` incl. the
  tooling-sync commit, master `af46702b05`; libplacebo d3d12 `e8db7705ad`,
  master `63fdd7db4d`); default branch `d3d12`, settings flags, descriptions,
  topics, and licenses (GPL-2.0 / LGPL-2.1 re-detected) restored; Oblivionevil
  re-invited with push permission (pending acceptance).
- Local checkouts needed no changes except the mpv `origin` URL repointed to
  `https://github.com/aufkrawall/mpv-d3d12.git`; in-repo references updated
  (README title, DOCS/release-build.md, THIRD-PARTY-NOTICES.md,
  llm-wiki/overview.md, CHANGELOG). Local folder name `mpvd3d12va` unchanged.
- Backups of the old repo settings: `build/audit/repo-backup-*.json`,
  `build/audit/topics-*.json`. Deleted repos remain restorable for 90 days
  (account Settings -> Deleted repositories).

## 2026-12-17 - Public-release prep: PII history rewrite (mpv d3d12)

- Pre-public audit found real usernames in fork history: the local user's name
  in local paths (16 delta commits, incl. absolute file-URI wiki links) and the co-maintainer's real name in 4 commits via a test-clip path, plus 3
  tracked `TOOLS/fg/__pycache__/*.pyc` blobs embedding absolute source paths
  and a `CLAUDE.md` symlink with an absolute target; pre-redacted profile-path
  forms still leaked the local folder layout.
  The libplacebo repo's pushed delta history was clean.
- Rewrote mpv refs (d3d12, backup/d3d12-pre-rebase, origin/d3d12 tracking,
  all 99 local tags) with git filter-repo, bounded by
  `^refs/remotes/upstream/master` so upstream commits kept their SHAs
  (verified: zero overlap between rewritten commits and upstream/master).
  Harness refs (refs/codex/*, refs/t3/*) deliberately excluded. Rules
  (`--replace-text` + `--replace-message`): repo-root paths -> `%REPO_ROOT%`,
  other `X:\Users\<name>` paths -> `%USERPROFILE%`, personal top-level folder
  names stripped from profile paths, absolute file:/// repo links -> relative, CLAUDE.md symlink target
  -> relative `AGENTS.md`; `TOOLS/fg/__pycache__` purged from all history;
  `--prune-empty never`.
- All fork-delta SHAs changed; wiki doc SHA references remapped via
  `.git/filter-repo/commit-map` (libplacebo-home commit references kept - that
  repo was not rewritten). d3d12 force-pushed with `--force-with-lease`;
  master fast-forwarded to upstream af46702b05 and pushed. Tags and the backup
  branch are never pushed.
- Verification: residual PII and layout pattern counts 0 over the full
  rewritten history; gitleaks clean on the outgoing range; delta counts
  preserved (220 d3d12 / 206 backup); build + version string OK. Pre-rewrite
  bundle backup: `build/audit/pre-rewrite-backup.bundle` (local, git-ignored);
  rules/scripts in `build/audit/` (replace-rules.txt, test_rules.py,
  verify-rewrite.sh, find-sha-refs.py, apply-sha-updates.py).
- Notes: old delta objects may linger on GitHub until its gc runs (repos still
  private); harness checkpoint refs were not rewritten and may keep old objects
  reachable locally; the libplacebo repo's local backup refs were not rewritten
  (its pushed refs were already clean).

## 2026-12-17 - Repository home moved to aufkrawall

Canonical repositories moved from `Oblivionevil/mpvd3d12va` / `Oblivionevil/libplacebo` to the existing forks `aufkrawall/mpvd3d12va` / `aufkrawall/libplacebo` (agreed with the previous maintainer; the public visibility flip is still pending). Repointed `build-release.py` (default `MPV_LIBPLACEBO_REPO`), the release workflow libplacebo checkout (deploy-key secret dropped; public HTTPS suffices after the flip), `AGENTS.md`, `DOCS/release-build.md` and this wiki. Before force-updating the forks, the retired pre-rebase `d3d12` history - including the deleted `private/*` tips `676443f6eb` (mpv) / `a838094d67` (libplacebo) and the old-fork-only frame-generation commits - was archived to a separate private repository, and the stale build tags on the old mpv fork were deleted. The `subprojects/libplacebo` checkout was a shallow clone (depth 1, 2026-08-03) and had to be unshallowed for the archive push. Open question before the visibility flip: current `d3d12` still contains frame-generation code (`video/out/fg/`) and `llm-wiki/frame-generation.md`; whether that content stays public is a user decision. Follow-up 2026-12-17: user decided to publish current d3d12 as-is (FG code included), redacted the local user name from the current tree (`AGENTS.md`, `debug-tools.md`; machine-specific file:// links converted to relative links), and put the public visibility flip on hold - both repos remain private for now. History rewrite executed later on 2026-12-17 (git filter-repo; upstream SHAs preserved, fork-delta SHAs changed) - see the history-rewrite entry above.

## 2026-12-17 - Vanilla compiled defaults + shipped mpv.conf

Compiled-in option defaults reverted to vanilla mpv master (verified field-by-field
and empirically via `build/mpv.com --no-config --list-options`); fork-only options
neutral (perfprofiling=no, video-start-prefill=no, HDR peak rate limits 0.0 =
disabled per libplacebo docs, percentile 0 = true peak). The customized configuration
moved into `etc/mpv-d3d12.conf`, which release archives ship as `mpv.conf` next to
mpv.exe (vanilla Windows exe-dir config layer, verified in options/path.c
`config_dirs` + osdep/path-win.c; `--include` files load even under `--no-config`,
verified empirically; no %APPDATA%/mpv config exists on this machine). Conf gained
`gpu-context=d3d12` and `video-start-prefill=auto`/`-wait=0.25` (previously compiled
defaults). Packaging (build-release.py + GH workflow) now also ships LICENSE.GPL,
LICENSE.LGPL and THIRD-PARTY-NOTICES.md (bundle is effectively GPL-3.0-or-later:
FFmpeg gpl+version3, x265, rubberband; license inventory verified from local
LICENSE files by a subagent). Harness: `code_default_errors` replaced by
`vanilla_default_errors` (sentinel manifest) + extended SHIPPED_DEFAULT_EXPECTED;
both return [] on the current build. Build passed (ninja mpv.exe mpv.com);
playback smoke left to the user. Done before public flip: HANDOFF.md (FG
hand-off doc) moved from repo root to `llm-wiki/log/fg-handoff.md`.

## 2026-11-13 - GPU scaling audit and HDR EWA anti-ringing correction

Reproduced false spatial detail, brightness bias and non-finite values in EWA
anti-ringing with linear HDR/signed RGB. Both the specialized sampler and the
D3D12 dynamic variant used soft-extrema weights assuming [0,1]. Track the
positive lobe's actual range and recompute its anti-ringing weights in normalized
coordinates only when that range expands; restore bounds before constraining
the original filtered signal. No CPU image work, extra GPU pass, precision
reduction or default changes. Offscreen physical-GPU renderer output for a
2..8 linear sinusoid changed from mean 6.6934 to 4.9961 (reference 4.9962),
with checked normalized SDR summaries unchanged. Added focused `gpu-scaling`
coverage for HDR, SDR, signed RGB, compute/fragment and split/single reductions.
Incremental build and the focused WARP/hardware regressions passed. Meson
regeneration hit the known sandbox-blocked Git Perl/empty AOM header issue;
regenerated all three headers with the required permissions and resumed Ninja.
See [scaling-quality.md](../scaling-quality.md) for the reproduction and remaining
manual quality/performance checks. No mpv playback/acceptance/benchmark runs.

## 2026-11-05 - Major bump to FFmpeg 9.0.2 (meson-9.0 port)

Upgraded FFmpeg from 8.1.2 to 9.0.2 via the GStreamer Meson port (`7cb50518315d038e0f8c585f9ea11195cbea7553` on `meson-9.0`).

1. **Build and patch adaptations:**
   - Updated `build-release.py` and `ci/build-win32.ps1` default `FFMPEG_REVISION` to `7cb50518315d038e0f8c585f9ea11195cbea7553` and added `meson-9.0` to the allowed revision lists.
   - Updated AMF headers from 1.5.0 to 1.5.3 (`AMF_VERSION = "1.5.3"` in `build-release.py` and `ci/build-win32.ps1`) to satisfy FFmpeg 9.0's updated AMF version requirement (`>= 0x1000500020000`). Ensured `download_amf_headers` validates the header version before using cached files and exposes headers at `subprojects/amf-headers/AMF`.
   - Adapted `subprojects/ffmpeg/meson.build` patching in `build-release.py`: supported the updated `libmysofa` dictionary signature in `meson.build` and verified all D3D12VA source patches (`d3d12va_mpeg2.c`, `d3d12va_decode.c`, `meson.build` reference query probe).
   - Synchronized `.github/workflows/release-on-merge.yml` and `DOCS/release-build.md` documentation with the new pin.

2. **Verification:**
   - Meson reconfigured cleanly with all 46 FFmpeg user options and hardware accelerations enabled (`d3d12va`, `amf`, `dxva2`, `nvdec`, `nvenc`, `cuvid`, `vpl`, `libplacebo`, `libass`, etc.).
   - Full incremental build completed cleanly: `build/mpv.exe` and `build/mpv.com` linked.
   - Verified `build/mpv.com --version` reports `FFmpeg version: 7cb5051831` with `libavcodec 63.1.102`.
   - Verified `build/config.h` confirms `#define HAVE_D3D12 1` and `#define HAVE_D3D12VA 1`.
   - Verified `build/mpv.com --gpu-context=help`, `--gpu-api=help`, and `--hwdec=help` show `d3d12` and `d3d12va`. No automated playback or acceptance tests launched.

## 2026-11-05 - Upstream master sync and rebase of mpv and libplacebo d3d12 branches

Synchronized local `master` branches of mpv and `subprojects/libplacebo` with their respective upstreams (`mpv-player/mpv` at `3138fc8eea` and `videolan/libplacebo` at `63fdd7db4d`).

1. **libplacebo:**
   - Rebased all 26 commits of `d3d12` onto upstream master.
   - Re-parented the initial root commit to `4860f4e476` (previous master tip) to maintain a clean linear patch stack.
   - Resolved merge conflicts in `meson.build` (bumped D3D12 API version to 388), `src/options.c`, `src/utils/frame_queue.c`, `src/renderer.c`, `src/include/libplacebo/renderer.h`, `src/tests/gpu_tests.c`, and `src/shaders/colorspace.c`.
   - Cleaned up conflict markers and verified clean patch stack on `d3d12`.

2. **mpv:**
   - Rebased 205 commits of `d3d12` onto upstream master `3138fc8eea`.
   - Resolved merge conflicts in CI workflows (`.github/workflows/build.yml`), `ci/build-win32.ps1` (`$ffmpegRevision`), `video/out/vo_gpu_next.c` (overlay upload, `remap_sdr`, `vrr_interp`), `player/video.c` (sparse streams & startup audio wait), `video/out/vo.c` (vsync `can_queue`), and `video/decode/vd_lavc.c` (`MP_D3D12_DEINT_MAX_REFS`).
   - Adapted `video/out/vo_gpu_next.c` and `test/gpu_range_conversion.c` to upstream libplacebo API change (`pl_frame_mix.timestamps` changed from `float *` to `double *`).

3. **Verification:**
   - Incremental build with `ninja -C build mpv.exe mpv.com` succeeded.
   - `build/config.h` confirms `#define HAVE_D3D12 1` and `#define HAVE_D3D12VA 1`.
   - Feature inspection confirms `d3d12` and `d3d12va` present in `--gpu-context=help`, `--gpu-api=help`, and `--hwdec=help`.
   - Both repositories kept on `d3d12` branch as default. No automated mpv playback or acceptance runs launched.

## 2026-10-31 - AV1 D3D12VA corruption and fallback on AMD (reference-only slots)

User report: artifacts and no hardware decoding for a 4K120 AV1 10-bit capture
on an RX 9070 XT. Isolated without mpv using `build/subprojects/ffmpeg/ffmpeg.exe`
framemd5 comparisons: D3D11VA matched software, D3D12VA corrupted from frame 9
and aborted with `No space for new Reference frame!`. Backported upstream FFmpeg
`bcd2c69e08` as `patch_ffmpeg_d3d12_reference_only` plus the CPU regression
`ffmpeg-d3d12-reference-only` (fails unpatched at frame 9). Afterwards 3,600
frames (start and +600 s) match software byte-for-byte. Details and anchors in
`debug-tools.md`. mpv.exe rebuilt; no mpv playback or acceptance runs.

## 2026-10-31 - AOM RTCD header build order for Meson

A fresh-checkout release build failed twice at `subprojects/aom-cmake/av1_rtcd.h`
and `aom_dsp_rtcd.h`: `cmake_run_ctgt` raised `OSError: [Errno 22]` writing
`__CMake_build/config/*_rtcd.h`, while the same command succeeded alone. Root
cause: AOM orders its libraries via `add_dependencies(<lib> aom_rtcd)`, and
Meson's CMake converter (`mesonbuild/cmake/interpreter.py`) keeps only
`ConverterCustomTarget` dependencies, so it drops the dependency on the
`aom_rtcd` OBJECT library. `ninja -t deps` showed 263 of 266 objects including
an RTCD header had no edge to its generator; clang-cl compiled them in parallel
and kept the configure-time headers memory-mapped (Windows rejects the rewrite;
Python maps the unlisted Win32 error to EINVAL). This is distinct from the
sandbox Git Perl failure that leaves the headers empty.

`patch_aom_rtcd_order` / `prepare_aom_rtcd_order` append a CMake block that adds
the three headers as sources of every target whose `MANUALLY_ADDED_DEPENDENCIES`
contains `aom_rtcd` (FATAL_ERROR when none match); `build-release.py` and
`ci/build-win32.ps1` download `aom-cmake` and apply it before setup. After
reconfigure all 266 consumers carry order-only deps on the generated headers.
Re-creating the fresh-build state (declared RTCD outputs and all AOM objects
deleted) and building with 24 jobs started every one of the 266 consumers after
its generator finished. `test_aom_patches.py` (`aom-build-patches`) covers
repeat application and drift. No mpv playback or acceptance runs.

## 2026-10-31 - maintained FFmpeg MPEG-2 D3D12VA reference fix

Integrated the confirmed root-cause fix through
`build-release.py:patch_ffmpeg_d3d12_mpeg2` / `prepare_ffmpeg_d3d12_mpeg2`.
Fresh preparation, `--skip-setup`, and `ci/build-win32.ps1` use the same
idempotent source transformation; unexpected patch anchors fail explicitly.
Only the I-picture path reserves a real previous D3D12 anchor, preserving
references for subsequent open-GOP B pictures without downloads, extra copies,
format/precision changes, or generic allocator changes. The FFmpeg checkout
remains generated/unversioned. This supersedes the diagnosis-only state below.

Incremental mpv.exe/mpv.com and FFmpeg builds passed. The new CPU-only
`ffmpeg-d3d12-mpeg2` test runs real FFmpeg start/parameter/allocator code for
all anchor slots, both field orders, consecutive B pictures, resource reuse,
self-referencing second fields, dummy/software/missing references, and reset.
It passes patched and fails at reference eviction with the original source.
The `ffmpeg-source-patches` test also passes (repeat application and drift).
Integrated D3D12VA readbacks match D3D11VA exactly on all 1,798 sample frames,
90-frame progressive open/closed GOP fixtures, and 120 frames after a 15-second
seek start, with no missing-index warnings. See `debug-tools.md` for anchors.
No mpv playback, benchmarks, or acceptance runs were launched. Other GPUs and
hardware decoding of separately field-coded pictures remain unverified.

Meson regeneration again encountered sandbox-blocked Git Perl, leaving the
three AOM RTCD headers empty. Regenerated them from the current AOM config
outside the sandbox and resumed Ninja successfully. The regression target
needs FFmpeg's private include paths without mpv's root include directory,
so private `config.h` resolves to the actual FFmpeg build configuration.

## 2026-10-31 - integrated prompt template improvements and developer tooling

Integrated the standardized agent and tooling baseline from
https://github.com/aufkrawall/llm-prompt-templates into this project.
Installed root CHANGELOG.md with an active ## Unreleased section and added
changelog-guidelines.md documenting user-facing bold-anchor entries. Added
secret-leak-prevention.md specifying mandatory pre-commit and post-commit
checks around all agent-created commits, with strict push blockers. Installed
the shared non-mutating Windows debugger discovery script at
TOOLS/discover-debug-tools.ps1 along with 	ool-paths.example.env and the
extended binary/hardening inventory at debug-tools-security-audit.md. Merged
the baseline agent instructions into AGENTS.md and debug-tools.md,
incorporating commit granularity, verification beyond exit status, economical
logging guidelines, and sandbox adaptation while preserving all project D3D12/mpv
constraints.
## 2026-10-31 - MPEG-2 block corruption isolated to upstream FFmpeg D3D12VA

Reproduced the user's interlaced MPEG-2 block corruption with standalone
FFmpeg, bypassing mpv and libplacebo rendering/deinterlacing. Full-clip
readback checksums differ from D3D11VA on 238 of 1,798 output frames, with
exactly 238 missing-surface-index warnings. Sparse early sampling missed the
affected B pictures. The open-GOP I-picture path clears the used-slot mask
without reserving the preceding anchor; allocating the I picture can evict a
reference that following decoded B pictures still require. Upstream master
retains this relevant logic. See `debug-tools.md` for anchors and reproduction.

An isolated FFmpeg diagnostic build reserves the valid previous anchor before
I-picture parameter construction: all warnings disappear and all 1,798 frames
match D3D11VA byte-for-byte. This is a root-cause experiment, not an integrated
production fix. Production source/binaries remain unchanged; dependency-wrapper
integration and focused regression coverage are follow-up work. Diagnostic
files remain unversioned under `temp/`. No mpv playback/benchmark/acceptance
was launched. The supplied performance session's zero drop/delayed/mistimed
counters cannot detect corrupt pixels.

Built the FFmpeg/ffprobe targets through `TOOLS/dev-shell.ps1`. The sandbox
blocked Git gzip's MSYS named-object creation; the same build succeeded with
escalated execution. No source workaround or toolchain PATH change was needed.

## 2026-10-30 - automatic D3D12 HQ GPU deinterlacing implementation

Added `d3d12vpp` and automatic native-D3D12 selection. Auto follows per-frame
interlace/parity flags, passes progressive frames through, and outputs both
fields as timed progressive GPU images. It prefers exact-format/color native
CUSTOM with queried temporal references (bounded at eight past/eight future),
otherwise libplacebo GPU BWDIF on the renderer's existing DIRECT queue. There
is no bob/download fallback. The compiled default remains no pending manual
visual/performance acceptance. Explicit `method=bwdif` supports comparisons.

The local driver advertises CUSTOM with zero temporal references but repeats
the first field at output index 1 in offscreen readback. Rate/index/repeat and
explicit per-call-field tests did not correct it. Zero-reference native modes
are excluded by the temporal quality policy; auto passes with GPU BWDIF here.
Native temporal modes on other hardware remain unverified. Source anchors,
API semantics, diagnostics, and remaining acceptance are in `deinterlacing.md`.

Private filter mappings/dispatch state import the existing device/DIRECT queue.
The filter and VO share the AV device lock for surface-fence publication;
renderer release also joins a newer native-reader fence before publishing a
larger value. Repeated surfaces share mappings and native state transitions.
The reference queue now preserves source PTS, outputs the EOF/format-tail
second field, sets field duration/FPS, and resets measured cadence. Fixed
native decode pools reserve temporal capacity even for runtime enable/manual
filter insertion. The FFmpeg shim's SDK reference-query probe now precedes
`tmpconfig.h` configuration and produces feature macro 1.

Incremental build and focused headless queue/GPU validation passed, including
WARP NV12/P010/P012 and physical-GPU NV12/P010 auto/forced BWDIF, both field
orders, static temporal detail, spatial interpolation, reset, and in-flight
batches. Added user-run depth-2 cadence/GPU/seek acceptance cases and docs;
Python SDK-probe/case/static checks, compiled-default metadata, Lua acceptance
mocks, and wiki routing/link/source-anchor/archive-preservation checks passed.
No mpv playback, benchmarks, or acceptance runs were launched. Visual quality,
temporal-native hardware, and total GPU P95/zero-drop acceptance remain pending.

## 2026-10-30 - automatic D3D12 GPU deinterlacing audit

Historical audit of the pre-implementation state; superseded above.

Confirmed from code and the existing executable's no-config option/filter
lists: `deinterlace=no`, parity auto; enabling automatic deinterlacing on
D3D12 selects software BWDIF through a CPU download. Libplacebo has GPU
BWDIF, but `vo_gpu_next` does not supply field metadata. The compiled
`deinterlace_d3d12` FFmpeg filter is manual, chooses driver CUSTOM or BOB,
and defaults to frame-rate output. None establishes automatic HQ GPU
deinterlacing. No dedicated D3D12 acceptance cases cover it.

The native API does support vendor HQ deinterlacing (CUSTOM), but the current
FFmpeg build compiles out the driver's temporal-reference query:
`CONFIG_D3D12_VIDEO_PROCESS_REFERENCE_INFO=0`. The SDK has the API; the Meson
port lacks the probe present in FFmpeg's `configure`. CUSTOM therefore uses
hardcoded one-past/zero-future references. This does not establish actual
failure on this GPU, but needs correction/validation before claiming HQ.

Recorded source anchors and future integration requirements in
`deinterlacing.md`: full field-rate cadence, progressive passthrough,
zero-copy/precision, filter/VO agreement, independent temporal source
mappings (the current shared mapper unmaps its prior source), PRE/POST,
and decoder surface lifetime. Documentation-only audit; no build, unit
tests, playback, benchmarks, or acceptance were run.

## 2026-10-30 - range hooks in PRE and native Shift+L conversion

Analyzed the supplied full-memory dump with matching local PDBs. Although
the dump has no exception stream, the VO thread is in WER below
`pl_dispatch_finish`, with its shader pointer NULL; its caller is
`render_frame_cached` in PRE. `MAINPRESUB` mpv user hooks can return a texture,
but PRE assumed `pass_read_image` always left a shader. It now materializes
the sampling shader with `img_sh` before writing the persistent PRE texture.
The source is still acquired only in PRE/FULL, never in a valid POST. A
once-per-renderer debug line identifies this path. The fix is in the local
libplacebo d3d12 repository (`97371d1759`); no upstream submission or push was made.

Added `video-range-conversion` to gpu/gpu-next: no, full-to-limited,
limited-to-full, limited-to-full-2x. Shared GLSL operates on premultiplied
RGB, preserves alpha, and retains out-of-range values. The native gpu-next
hook modifies its input shader in place and returns SIG_NONE to preserve
image geometry, including shaders without fixed output dimensions. Each
mode has a distinct cache signature. Shift+L cycles these modes as a weak
built-in binding; existing input.conf/script bindings still override it,
and configured user shader lists are untouched. See `display-color.md`.

Validation: incremental mpv.exe/mpv.com build succeeded; the new
`meson test -C build --no-rebuild -t 2 gpu-range-conversion` passed (0.35 s,
offscreen WARP). It reads back native levels/alpha, compares full vs split
PRE/POST rendering for original single/repeated hooks and live mode changes,
and asserts the source acquisition lifetime. The extended libplacebo user
shader regression source compiled with the configured toolchain; its full
GPU suite was not run. Shipped-default manifest and acceptance case
construction checks passed; a Lua mock exercised native/custom cycles and
failure detection. Added user-run depth-2 acceptance cases, including real
Shift+L precedence and a required PRE texture diagnostic. No mpv playback,
benchmarks, or acceptance runs were launched; hardware playback remains
unverified.

Build recovery: the sandbox denied Git Perl's MSYS named-object creation
during automatic Meson regeneration, silently leaving AOM RTCD headers
empty. Regenerated all three from the current config outside the sandbox
and resumed Ninja successfully; no dependency source patch was required.
Do not work around these undeclared-function failures with stale headers
or by disabling AOM. Avoid invoking dev-shell twice in one PowerShell
process: vcvarsall can exceed cmd's line-length limit after PATH expansion;
enter once and run subsequent commands directly, or use a fresh shell.

## 2026-10-29 (implementation) - paused refresh keeps a VRR panel at max rate

Re-examined the "no app-local solution" conclusion below: it framed the goal
as disabling driver VRR. The symptom is the missing present cadence instead -
a VRR panel follows Present(1) as well, display-sync playback presents every
refresh, and a paused player stops presenting. Implemented
`--d3d12-vrr-pause-refresh=auto|yes|no` (default auto): while paused the VO
loop re-presents the cached frame, paced by flip-queue back-pressure, so the
panel stays at its maximum rate without touching driver settings. Details and
trade-offs in `d3d12-sync.md`. Unit test + two acceptance cases added.

Build environment after the Python 3.14 -> 3.15 upgrade: no `build/` existed,
and the user-PATH `meson.exe` launchers (Python314t/Python314 Scripts) point
at removed interpreters. Meson 1.11.2 was installed for Python 3.15 with
`pip --user` (its Scripts dir is not on PATH; the build was run with it
prepended for that process only). `build-release.py`'s `.tools/python3.exe`
shim was a stale 3.14 launcher copy (freetype setup died with 0xC0000135,
STATUS_DLL_NOT_FOUND); `ensure_python3_shim()` now refreshes the shim when it
differs from the running interpreter. Full build and `meson test d3d12-vrr`
passed. Not verified: the physical refresh rate while paused (user-run).
With the user's approval the user PATH entry for the Python314t Scripts dir
was replaced by the Python315 one, so new shells resolve `meson` to 1.11.2.
`%APPDATA%\Python\Python314\Scripts` stays on PATH (after it) because it
still provides working native `ruff.exe` and `ninja.exe`; its pip launchers
are dead.

## 2026-10-29 (follow-up) - NVIDIA confirmed; driver-wide pause toggles excluded

The user identifies NVIDIA G-SYNC Compatible and explicitly rejects disabling
VRR in the driver on pause. A temporary direct NVAPI probe completed before
that constraint arrived: initialize/get/set succeeded, and a second process
observed the disable flag, establishing shared display state on this system.
The restore call succeeded; its immediate read returned `NVAPI_DATA_NOT_FOUND`,
but a fresh subsequent query confirmed the original enabled state, splitting
flag and interval. No physical refresh measurement or mpv run was performed.

Do not integrate display-wide driver switches or profile rewrites for this
feature. The existing swapchain Present(1) pause request remains in place.
Microsoft documents that ResizeBuffers cannot toggle ALLOW_TEARING; swapchain
recreation has not been tested as a VRR release mechanism and is not a proven
fix. No supported per-swapchain suspension API guaranteeing fixed refresh was
identified. No runtime source changes, build, or playback tests this turn.

## 2026-10-29 - pause suspends managed VRR, not necessarily driver VRR

User reports working D3D12 VRR playback but persistently low physical refresh
while paused. Rechecked the existing path: `vo_gpu_next` forces a redraw on
pause while managed VRR is active; `mp_d3d12_vrr_target()` rejects paused
playback; the context restores the configured Present interval and clears
`display-vrr-active`; libplacebo omits ALLOW_TEARING for nonzero intervals.
There is already a unit pause gate and a Lua acceptance case, but neither
proves physical refresh or driver VRR release. No new runtime measurements.

Corrected the manual's unconditional promise of returning the panel to fixed
refresh. The earlier note below that present frequency is the "only lever"
was too broad: NVIDIA NVAPI exposes a display adaptive-sync disable flag,
and AMD ADLX exposes a display FreeSync toggle. These are possible vendor
integration routes, not implemented or hardware-validated solutions. Driver
applicability, ownership/restoration, and effects on other applications need
verification before adopting display-scoped controls. Raising OSC frequency
only addresses active redraws, and repeating full renders is still rejected.

Documentation-only change; no build, unit tests, mpv playback, benchmarks, or
acceptance runs were performed.

## 2026-08-31 - preserve aspect ratio across D3D12 fullscreen transitions

A 3840x1600 (2.40:1) source rendered correctly in an aspect-matched window,
but entering a 3840x2160 fullscreen client could deform the image. Source
metadata, crop, mpv aspect math, and configuration were correct. The fault was
the asynchronous Win32/D3D12 resize boundary: the HWND changed size before the
VO thread called `ResizeBuffers`, and `DXGI_SCALING_STRETCH` allowed DWM to
stretch the old backbuffer across the new 16:9 client.

libplacebo HWND swapchains now use `DXGI_SCALING_NONE`, and every successful
`ResizeBuffers` is checked against `GetDesc1`. mpv independently verifies the
actual width and height, skips rendering into a stale backbuffer after a
failed resize, retries at the next frame boundary, and resets VRR timing only
after recovery. `swapchain-resize` perf events expose requested/actual geometry
and retry outcomes. The core aspect test pins 280-row top/bottom bars for
3840x1600 -> 3840x2160 and no bars for 1920x800. The libplacebo WARP test
reached and passed the new 64x64 -> 80x48 descriptor/scaling assertions; its
broader run remains red later in pre-existing HDR-metadata/tearing assertions,
outside this resize path. No media playback was launched automatically.

## 2026-08-30 (late) - review of the last-7-days commits (mpv d3d12 + libplacebo d3d12)

Full review of every commit from 2026-08-23..08-30 in both repos, reading the
final state against its consumers rather than trusting the commit messages.
The week's series (managed VRR 8dc25266f5..c3d3ce2614, ahead-prepare stall
fix 2fe4617d37 + libplacebo 813b1ac26c, FG backends 9acf1e62c8, EDID floor
f6a4bf6ea2) held up; two defects found and fixed, several suspicions
investigated and cleared.

- **Fixed: `vrr_multiple()` integer-cast overflow** (`f3b98c63f4`).
  `ceil(want / video_rate)` was cast to int unbounded; an absurd
  `--d3d12-vrr-min-rate` overflowed it (UB; on x86 a wrapped negative that
  silently engaged VRR at the bare video rate). `want` is now clamped to the
  cap before the cast and the largest fitting multiple is derived in O(1);
  the decrement loop stays as the float-rounding guard. Unit test
  `test_min_rate_overflow` (would fail pre-fix with 24 instead of 120 Hz).
- **Documented, not changed: the EDID range-limits offset-flag asymmetry**
  (`9ee3621569`). The min +255 flag is applied only when the max flag is set.
  The kernel honors the bits independently, but a lone min flag implies
  min > 254 >= max, so no sane range can use it - the two models are
  equivalent on every range that passes `range_sane`, and for a sloppy
  encoder's spurious flag the current behavior (ignore, keep the descriptor
  usable) is strictly better than the kernel's (reject, fall back to the
  guess). Commented in `edid.c` and pinned by a `w32-edid` test case; do not
  "fix" this to the kernel model without reconsidering.
- **Cleared suspicions (verified correct, do not re-litigate without new
  evidence):** the `retime_frame_for_display_grid` scaling (num_vsyncs and
  ideal_frame_vsync_duration scale by new/old interval; wall-time preserving
  in both directions); the player A/V phase rebase (c3d3ce2614) on a clock
  change - the rebased offset cancels only the presentation-epoch step; the
  rebase is armed and consumed on the main thread only (no race).
  *Corrected 2026-12-23:* this did not hold for the rebase to 0 after a start or
  seek, which hid any real offset for the rest of playback; `update_display_fps` retimes
  under `in->lock` on the VO thread only, and every `vrr_report_rate()`
  fires with a rate that actually changed, so no reset-without-retime gap;
  libplacebo `pl_d3d12_record_bufs` descriptor ranges are fence-recycled
  page allocations (no leak); the synth POST key (`rr->synth.pre_key`) is
  computed from the same `img[0]` the POST call passes; display-change
  during the fixed fallback is covered by the blocked/unblock and
  focus-return paths (the stale-divisor window requires blocked +
  focus-only + unfocused + monitor change + never focused again);
  `window_minimized` is runtime-updated by w32 (option write at WM_SIZE),
  so the minimized gate works; the `get_vsync` early return at
  `sync_interval != 1` predates the VRR series (fork base e20f3e57b9), so
  the settling fallback's lack of feedback there is a pre-existing
  sync_interval != 1 limitation, not a regression.
- **Left alone deliberately:** `fixed_fallback_vsync` flags a timing
  discontinuity on any non-1-slot submission spacing (conservative but
  bounded; the managed path normalizes via unfilled-slot counts instead -
  the fallback is a rare transient state); pacing-error stats are not
  flushed on fallback retargets (counters are already zero there -
  `vrr_pace_stats` only accumulates under managed VRR); the rate filter
  mixes ~9 frames of old cadence at a playlist transition before the
  stability gate switches (self-healing, ~1.5 s).

Validation: `ninja -C build mpv.exe mpv.com` green, `meson test -C build
-t 2` 268/268. No mpv or acceptance run was launched (user-run per policy).

## 2026-08-29 (latest) - exact-cadence auto VRR and versioned AMD VSDB parsing

A 21.33 s field profile at 60 fps / 240.021 Hz recorded 45 output drops,
4,686 delayed and 1,054 mistimed frames. Managed VRR never engaged
(`dx_vrr=0`, no pacing samples), while the fixed-path DXGI estimator relocked
repeatedly and the render loop produced 15,011 presents for 1,276 source
frames (~704 presents/s). The main 33-frame drop burst followed a 322 ms
present-feedback interval; its rows had no draw or flip work. Root cause: the
`auto` integer-cadence escape declined the managed path at the exact 4:1 ratio
even though driver-side windowed VRR had already made the physical clock
variable, leaving sync-interval-0 presents without the mandatory pacer.

`auto` now requests managed VRR for every otherwise eligible cadence. Its
existing DXGI confirmation still rejects a panel stuck at the nominal rate and
reverts after 3 s, while all capability/focus/pause/frame-generation/
display-sync/FPS-override/rate gates remain unchanged. The target for the
field panel's 92-240 Hz range is 120 Hz.

The same panel exposed an independent EDID parser error: AMD VSDB v1-v3 place
feature flags before the minimum, while v3 carries its maximum in an extended
field. The old parser and fixture treated the feature byte as the minimum and
were one byte short. Parsing is now versioned; a sanitized PG32UCDP fixture
asserts 92-240 Hz and a synthetic v3 fixture covers the extended maximum.

## 2026-08-29 (earlier) - VRR round 2: real panel floor from EDID, pause suspension, sub-slot present pacing

User report on the working VRR path, four items. Two were already correct, two
were real gaps.

- **The monitor's OSD reads 117-122 Hz for a 120 fps clip on a declared
  120 Hz grid.** Not the estimator, the panel: under VRR the panel refreshes
  *when the present arrives*, so the pacing wait's wake-up jitter is refresh
  jitter one-for-one. `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` still returns a
  few hundred microseconds late, and +-0.2 ms on an 8.33 ms slot is exactly
  117-122 Hz. `vrr_sleep_until()` now sleeps to a margin short of the slot and
  spins the rest; the margin tracks the timer's observed overshoot
  (`mp_d3d12_vrr_spin_update()`, decayed maximum, clamped to
  [50 us, min(1.5 ms, slot/4)]), so it is as small as the machine allows and
  bounded in CPU. A rate-limited `D3D12 VRR pacing:` verbose line reports mean
  and max |present - slot| plus the current margin - that is the number to
  read if the panel's OSD still wanders.
- **Multiple LFC (24 fps at 3x on a 120/144 Hz panel) already worked** - the
  multiple rule was never a doubling rule. In `auto` it is declined for
  *integer* cadences on purpose (24/120 = 5 exact vsyncs is already uniform;
  VRR would only pull the desktop down for nothing). No change.
- **Pausing left the panel on the declared grid**, so with no presents
  arriving it self-refreshed at its own floor - the whole desktop at 48 Hz for
  as long as the video stayed paused. `paused` is now a gate in
  `mp_d3d12_vrr_target()` (`vo_get_paused()`), and because the decision lives
  in the per-present state machine while a paused player may never present
  again, `VOCTRL_PAUSE` in `vo_gpu_next.c` forces one redraw when
  `vo_get_vrr_active()` - the same shape as the interpolation case beside it.
  Engage/disengage log at verbose for this transition only (frame stepping
  toggles pause once per keypress). Acceptance: `d3d12-vrr-pause-suspend`.
- **Narrow VRR ranges (50-75 Hz) were mishandled**, and this is the root cause
  fix the other three lean on: the `FLOOR_RATIO 0.5` guess assumes
  `max >= 2 x min`, which is exactly what a display too narrow for LFC does
  not satisfy - 24 fps there declared 48 Hz, under the panel's 50 Hz floor.
  The floor is not unknowable after all: the monitor states it in its EDID.
  `video/out/win32/edid.c` (pure, unit tested) parses the AMD FreeSync and
  HDMI Forum vendor blocks and the base Display Range Limits descriptor;
  `displayconfig.c` locates the blob via the monitor's device interface path
  in `SYSTEM\CurrentControlSet\Enum\...\Device Parameters`; `w32_common.c`
  caches it per monitor in one atomic and answers
  `VOCTRL_GET_DISPLAY_VRR_RANGE` without a dispatch hop. `vrr_multiple()` was
  restructured around it: the cap and a *stated* floor are hard constraints,
  everything else (the margin, the doubling, `--d3d12-vrr-min-rate`, the
  guess) is a preference that yields to the cap - and when the two hard
  constraints leave no multiple at all, VRR declines instead of declaring a
  rate outside the panel's range. Common cases are bit-identical (60/144 ->
  120, 24/144 -> 72, 120/144 -> 120); what changes is narrow panels (24 fps on
  50-75 now 72 Hz, was 48) and wide ones (24 fps on a 48-165 panel now 72 Hz
  rather than the 96 the guess forced).
- **Follow-up the same session: suspending on pause is necessary but not
  sufficient.** User: the panel still drops to 48 Hz while paused *when the
  mouse moves and the OSC redraws*. Traced, not guessed: while paused mpv's
  only presents come from OSC redraws, and `player/lua/osc.lua` caps those at
  `tick_delay = 1/60` with `tick_delay_follow_display_fps = false` by default.
  16.7 ms plus render time plus Lua timer jitter is reliably past 20.8 ms, so
  a panel that follows the app's presents lands on its 48 Hz floor. This is
  independent of the VRR state machine - G-Sync/FreeSync for windowed mode is
  a driver property of the window, so an app in independent flip drives the
  panel whether or not mpv ever engaged managed VRR, and mpv's only lever is
  how often it presents. `--script-opts=osc-tick_delay_follow_display_fps=yes`
  raises the OSC to the display rate and with it the panel, while the OSC is
  on screen; a fully idle window has no lever at all and idles like any other
  idle window on a VRR desktop. Do **not** answer this with a repeat-presenter
  in the VO - see the `grid_repeat` entry below for why that was reverted.
- Open: the DisplayID 2.0 Adaptive-Sync data block is not parsed. A display
  that states its range *only* there falls back to the range-limits descriptor
  and from there to the guess - i.e. to the previous behaviour, never worse.
  Unverified on hardware: whether disengaging on pause actually returns the
  desktop to its nominal rate depends on the driver leaving independent-flip
  mode, which only a real panel can confirm.

## 2026-08-29 - the vanishing estimated refresh rate was convergence; seek flap in the new sync gate

User: "estimated display refresh rate element in lua overlay still disappears
after ca. 10 seconds", after the `vo.c` fix in the entry below. Settled from
the user's own profiling sessions rather than by guessing.

- The `vo.c` fix *is* good: in the post-fix session (16-28-37, built from
  `da91fe52e-dirty`) `est_interval_us` is only unknown for the first 12
  startup frames and never zero again, where the pre-fix session (16-26-25)
  had it collapse repeatedly.
- The remaining symptom is **not a dropout**. `append_fps()` in
  `player/lua/stats.lua` collapses the specified and estimated rates into one
  line when their OSD strings match (4 decimals, trimmed), and drops the
  labels when it does. Under managed VRR the pacer realizes the declared rate
  essentially exactly, so the estimate converges onto it: declared
  119.969167 Hz; estimated 120.4160 at 1.4 s, 120.0017 at 8.9 s, locked at
  119.9692 from ~10.2 s - the same OSD string. The line then reads
  `Refresh Rate: 119.9692 Hz` with no label, which is exactly what an
  unavailable estimate looks like. Now labelled `(specified = estimated)`, so
  agreement is visible instead of silently indistinguishable from absence.
  This is the one place worth knowing: the two are different measurements
  (declared vs. measured from presentation feedback), so their agreement is
  the interesting result, not redundant noise.
- The same log exposed a **regression from the previous entry's display-sync
  gate**: it acted on a single non-display-synced frame, and a seek produces
  one. 15.273 s seek reset -> 15.274 `disengaged (display sync is off)` ->
  15.282 re-engaged. That 8 ms transient cost two present-mode switches, an
  estimator reset, interpolation un- and re-suppressed, the declared rate
  round-tripping 119.969 -> 143.963 -> 119.969 through the core, and a fresh
  3 s auto-confirmation window. Whether the core display-syncs is a *mode*;
  the per-frame signal is not. `mp_d3d12_vrr_sync_update()` now debounces it:
  synced answers immediately, unsynced only after
  `MP_D3D12_VRR_UNSYNCED_FRAMES` consecutive frames, and `-1` (nothing
  queued) is not an observation. Pure and unit-tested (`test_sync_debounce`).
- Method note for next time: `est_interval_us` is column **26** of
  `frames.tsv`, `jitter_pct` is 27. Reading 27 as the interval makes a
  perfectly healthy jitter decay (6.3 -> 0.001) look like the estimator
  collapsing to zero.

Validation: `ninja -C build mpv.exe mpv.com` green, `meson test -C build -t 2`
green. No mpv or acceptance run was launched by the agent.

## 2026-08-29 (earlier today) - VRR follow-ups: floor-aware multiple, time-based restart, display-sync gate, estimator dropout, one toolchain env

Follow-up to the review below, answering "is there a more correct approach?"
for the three items it had deliberately left alone, plus a user report.

- **`vrr_multiple()` now targets the panel's VRR floor, not a blind doubling.**
  The declared grid is only the panel's *refresh* grid while the target is
  above the floor; below it the panel runs driver LFC and refreshes 2-3x per
  declared slot at an arbitrary phase. Doubling did not achieve that: 24 fps
  doubled is 48 Hz, sitting exactly *on* the typical 48 Hz floor, the worst
  place (LFC hysteresis plus the flicker region the doubling was meant to
  escape). No API reports the floor, but LFC needs `max >= 2 x min`, so half
  the maximum bounds it. The rule is the *smallest* multiple clearing every
  floor (half the refresh rate, the doubling minimum,
  `--d3d12-vrr-min-rate`), so the present rate does not run away either -
  24 fps on 240 Hz declares 120 Hz, not the 216 Hz the largest fitting
  multiple would give. Changed targets: 24/144 48 -> 72, 30/165 60 -> 90,
  15/144 30 -> 75. Unchanged: 60/144 = 120, min-rate 90 on 24/144 = 96 (so
  the `d3d12-vrr-auto-engage` acceptance case is unaffected).
- **The pacer restart horizon is wall time.** It measures a panel property (a
  VRR display self-refreshes while it waits, so after ~100 ms the grid's phase
  means nothing). As a slot count the same constant restarted after 50 ms at a
  declared 240 Hz and only after 250 ms at 48 Hz - discarding the core's whole
  vsync sample ring most eagerly where slots are shortest.
  `mp_d3d12_vrr_pacer_restart_qpc()` derives it and the pure pacer takes it as
  a parameter, so it still knows nothing about QPC frequencies.
- **The `--video-sync=audio` note in the previous entry was wrong.** VRR could
  never engage there: `frame->ideal_frame_duration` (the target's video-rate
  input) is only produced by `handle_display_sync_frame()`, so the rate EMA
  never validates. The real hole was a *runtime* switch away from display
  sync, which froze the EMA and kept a stale target alive. Now gated
  explicitly on `vo_get_display_synced()` (tri-state 1/0/-1, so an
  out-of-band redraw with nothing queued cannot flap the state machine), which
  also invalidates the EMA. Acceptance case `d3d12-vrr-video-sync-gate`.
- **`estimated-display-fps` kept vanishing in the stats overlay** (user
  report). `update_vsync_timing_after_swap()`'s timing-discontinuity branch -
  a fork addition from the VRR work - zeroed `estimated_vsync_interval` and
  `estimated_vsync_jitter`, which is what makes those properties report
  unavailable. Blank for one frame at best, and for `DELAY_VSYNC_SAMPLES`
  more whenever a non-display-synced frame followed and reset
  `num_successive_vsyncs` (i.e. after every seek/unpause under managed VRR,
  where each pacer re-anchor raises the flag). Dropping the *sample history*
  is what the flag is for; the derived estimate is now kept. Nothing
  re-derives `vsync_interval` from it in that branch either, so scheduling is
  unchanged.
- **One toolchain environment, three entry points.** `build-release.py` grew
  `--print-env` (the vcvars + LLVM/NASM/Rust/shim environment as KEY=VALUE,
  diffed against the inherited environment so nothing unrelated leaks), and
  `TOOLS/dev-shell.ps1` / `TOOLS/enter-dev-shell.ps1` now import it instead of
  each re-detecting the toolchain with hardcoded paths. `dev-shell.ps1` also
  accepts plain argv (`.\TOOLS\dev-shell.ps1 ninja -C build mpv.exe mpv.com`)
  next to its documented `-- "<command line>"` form. The actual gap was
  documentation: CLAUDE.md described the loop as a bare
  `ninja -C build mpv.exe mpv.com` and never mentioned either helper, so the
  failure mode ("cannot find the file specified" from the .rc step, `lib.exe`
  missing at static-link) looked like a broken build directory. CLAUDE.md and
  `DOCS/release-build.md` now name the shell as a prerequisite.

Validation: `ninja -C build mpv.exe mpv.com` green, `meson test -C build -t 2`
267/267 ok, all three shell entry points exercised. No mpv or acceptance run
was launched.

## 2026-08-29 (earlier) - VRR review: five correctness fixes, no behavior guesses

Review of the four managed-VRR commits (`8dc25266f5`..`2fe4617d37`) plus
libplacebo `8c0378d62b`, after the user confirmed VRR now mostly works.
Nothing here was observed in a field log - these are defects found by
reading the state machine against its consumers (`vo.c`, `dxgi_vsync.c`,
`w32_common.c`). No mpv run was launched; unit tests are green (267/267).

1. **Skip count rounded a wall-clock difference.** `get_vsync()` derived the
   unfilled-slot count from `lrint((slot - prev_slot) / slot_qpc) - 1`, but a
   late present is deliberately not on its slot's timestamp, so any overrun
   past half a slot invented a skip - a spurious `vo-delayed`, a wrong
   `base_vsync` re-anchor and a shrunken interval sample, exactly in the
   regime the count describes. The pacer now exposes the consumed slot's grid
   index (`pacer.index`) and the context differences those.
2. **`auto` could confirm a display that ignores us.** An LFC multiple
   landing on the panel's own nominal rate is indistinguishable from a fixed
   panel, and tear-presenting at an exact divisor of a fixed grid parks a
   stationary tear line. At that revision this was reachable via
   `--d3d12-vrr-min-rate`; with exact-cadence auto engagement it is now a
   normal safety path. `mp_d3d12_vrr_confirmed()` takes the
   nominal rate and rejects `n >= 2` matches that coincide with it.
3. **The estimator's aliased-seed check fought managed VRR.** It is fed
   `vo_get_display_fps()`, which while engaged is our own declared target, so
   every genuine LFC multiple looked like counter aliasing and cost seed
   windows. Feeding the physical rate instead only moves the problem (then
   the *follow* case looks aliased - a declared 48 Hz grid on 144 Hz is
   exactly 1/3). Fix: keep the nominal physical (needed for honest logging
   too) and switch the heuristic off under variable refresh
   (`mp_dxgi_vsync_set_variable()`).
4. **`--display-fps-override` broke the declared grid silently.**
   `update_display_fps()` prefers the override over the reported rate, so the
   declared target never reached the scheduler: it placed slots on the
   overridden grid while the pacer presented on the declared one
   (60 fps content, declared 120, override 144 -> 50 fps playback). The docs
   already claimed the two were incompatible; now the decision function
   enforces it. Acceptance case `d3d12-vrr-fps-override-gate`.
5. **The panel's rate was frozen at engage with no way to notice a change.**
   While engaged, VOCTRL_GET_DISPLAY_FPS returns the declared target, so the
   physical rate is unobservable through the core. The intercept moved
   *after* `vo_w32_control()` and caches the real answer; the state machine
   disengages on a >= 0.5 Hz move (window dragged to another display, mode
   change). Only `VO_EVENT_RESIZE` was handled before, and a monitor change
   without a resize left a target built from the old panel's rate.

Smaller: `vo_set_vrr_active(false)` on context uninit (the `vo` outlives the
ra_ctx on a gpu-context switch, and a stale flag keeps interpolation
suppressed); `timing_jump` cleared on engage/disengage; the interpolation
suppression now logs both directions (a log that only ever shows the
suppression cannot say whether interpolation came back).

Open / not changed at the time (all three addressed in the entry above; the
`--video-sync=audio` claim there turned out to be wrong - VRR could not engage
under audio sync at all, because the rate EMA never validates):
- `--video-sync=audio` + `--d3d12-vrr=yes` still engages.
- `vrr_multiple()` still defaults to m = 2 regardless of headroom.
- `MP_D3D12_VRR_PACER_RESTART_SLOTS` is a slot count, so the restart horizon
  scales with the declared rate (250 ms at 48 Hz, 50 ms at 240 Hz) even
  though its comment justifies it as "~100 ms, the horizon vo.c uses".

## 2026-08-29 (earlier still) - VRR prepare collapse: compatible FBO reuse + one acquire

- User profile `Programme/mpv/perfprofiling/2026-08-29_02-30-41`
  (the supplied path had an extra separator before `_02-30-41`) captured
  729 output drops, 3479 vo-delayed and 722 mistimed frames in 14.42 s.
  `flip:prepare` was the stall (p95 21.50 ms, max 119.50 ms), while
  `swap:present` p95 was 0.50 ms and `flip:submit` p95 0.25 ms. This rules
  out the VRR pacer and DXGI Present as the primary bottleneck.
- Two coupled renderer defects amplified each other:
  1. libplacebo blindly popped the newest `frame_fbos` texture and passed it
     to `pl_tex_recreate`; if size/format/capabilities did not match, a real
     destroy/reallocate followed. The log contained 676 prepare-path
     recreations of 3628x2041 RGBA16F (~59 MiB each).
  2. `prepare_frames_ahead()` mapped a new pending frame separately for PEAK
     and PRE, blanket-marked the whole pending list `pre_done`, and POST
     reacquired the D3D12VA source even when a valid PRE composite existed.
     Every redundant acquire can insert another decode-fence wait into the
     shared DIRECT queue; the profile recorded 1485 late maps on 572 frames.
- Fix: the frame-cache pool now selects an exact-compatible texture using the
  same dimensions/format/capability predicate as `pl_tex_recreate`, retains
  incompatible variants in a bounded eight-entry pool, and evicts explicitly.
  mpv keeps one mapped metadata snapshot per pending entry, marks only the PRE
  actually dispatched, and runs the early peak histogram while that PRE owns
  its single source acquire. A keyed/validated POST consumes the PRE texture
  without source acquire; stale metadata, options, target, crop, resize, seek
  or cache generations invalidate it and fall back to FULL safely.
- Regression coverage in libplacebo uses an initially textureless source whose
  acquire callback supplies the plane, checks PRE+POST acquires once, checks
  empty-crop FULL fallback, and verifies an older compatible RGBA16F pool entry
  is selected instead of recreating the newest incompatible one.
- The profile exposed a second TSV formatter mismatch: a missing `%lld` for
  `skipped_vsyncs` shifted every later vararg/type and made the DXGI tail
  unreliable. The writer now emits the declared 39 base fields / 50 fields
  with DXGI data.
- Validation: `git diff --check` clean and `ninja -C build mpv.exe mpv.com`
  green after a full Meson regeneration. The default superbuild has
  `libplacebo:tests=false`; temporarily enabling it cannot register the GPU
  test because Meson rejects the recursive `ffmpeg -> libplacebo -> ffmpeg`
  dependency, so that deterministic test remains unexecuted here. No mpv,
  acceptance or benchmark run was launched. Manual VRR depth-2 playback and a
  fresh profile remain required; after warmup expect no repeated full-size
  `renderer frame cache` recreations, zero drops/delays/mistimes, and GPU p95
  below 80% of the frame budget.

## 2026-08-29 (later) - VRR: pacer phase, honest skips, grid_repeat reverted

- Fourth field report (01-39-13, this build had `grid_repeat`): 735 drops,
  735 mistimed, **0 vo-delayed**, 477 repeat presents, content rate down to
  46 fps. Perfect for the first ~4 s (120 real fps, flip = one slot), then a
  permanent collapse to 5 real frames/s against 81 repeats/s.
- Four defects found and fixed:
  1. `grid_repeat` free-ran during any hole (its gate read `in->prev_vsync`,
     which `do_redraw` never updates) and every repeat cost a declared slot
     plus a full redraw, so real frames always landed a slot late. Reverted.
  2. The pacer re-anchored its grid on every overrun, which made each
     overrun a permanent shift of the declared timeline (one-sided rate
     limiter + moving origin = unbounded delay at m = 1). It now keeps the
     phase and only restarts on a real break (12 slots).
  3. `get_vsync()` hardcoded `skipped_vsyncs = 0`, so the core never learned
     a slot was lost and paid for it later as A/V drift -> frame drop. It now
     reports the unfilled declared slots; vo.c normalizes the interval sample
     by `skipped + 1` so the gap cannot poison the refresh estimate.
  4. `update_vrr_state()` did a synchronous `mp_dispatch_run` to the win32
     GUI thread (VOCTRL_GET_FOCUSED) on every present. `w32->focused` is now
     an atomic answered without the hop, and it is only queried when
     `--d3d12-vrr-focus-only` is set. Pacing also uses one persistent
     hi-res waitable timer instead of mp_sleep_ns()'s per-call timer +
     NtSetTimerResolution pair.
- Fifth field report (02-11-35, with those fixes): the pacing itself is now
  demonstrably correct - multi-second stretches at exactly 120.000 measured
  Hz, est_interval locked, 0 skips, flip = one slot - and the run *recovers*
  from stalls, which it never did before. vo-delayed is non-zero (839), i.e.
  the core finally sees the misses. But playback still collapses: flip climbs
  to 30-120 ms with draw/rnd staying at ~0.6 ms, and every collapse starts on
  a `decode-behind` event (renderer maps a surface whose decode fence has not
  signaled, which puts a GPU wait into the DIRECT queue ahead of everything
  submitted after it).
- Open: where the 30-120 ms of flip time actually goes. Added the
  instrumentation to answer it rather than guess - flip is now split into
  submit/swap(pace,present)/prepare, and every hwdec map records its
  decode-fence deficit (`dec_behind`, `dec_late_maps`, plus a summary line).
  Hypothesis to test with the next profile: a late decode stalls the DIRECT
  queue, libplacebo runs out of command allocators, and the CPU then blocks
  in submit/prepare - i.e. the amplification, not the initial miss, is what
  makes a 5 ms hiccup a 60 ms one. Also unverified: whether the fixed hwdec
  surface pool has room for `--vd-queue-max-samples` (default 8 in this
  fork) frames at all - `hwdec_get_extra_frames()` only counts VO frame refs
  + 3, and vd_lavc now logs the pool breakdown at -v so the next log says.

## 2026-08-29 (late) — VRR: supply holes must not idle the panel

- Third field report (00-43-09, no game running): the sample ring stayed
  clean (est locked at 8335.7 µs, jitter 0.000 — the discontinuity fix
  works), but the panel still collapsed to ~44 fps with 848 drops. Root
  cause of the visible collapse: under VRR the panel refreshes per present,
  so every pipeline hole (drop-burst drains the 8-sample vd-queue → decode
  refill hole → av_diff gap → bigger burst; plus GPU overrun past the slot,
  flips 14-25 ms) idled the panel — the fixed-rate panel would have kept
  scanning at 144 Hz with repeats. User's backbuffer intuition, confirmed.
- Fix: `grid_repeat` in vo_thread — while playing with VRR engaged and a
  display-synced current frame, present the last frame on the paced grid
  (via do_redraw) whenever the core misses a full extra slot; the pacer
  rate-limits repeats to the declared rate. Context detects un-sampled grid
  presents (last_reported_slot_qpc lagging > 1.5 slots) and flags a
  timing discontinuity so the sample ring re-seeds. Repeat rows visible in
  perfprofiling as pts_s=-1 / est=-1.
- Also fixed: `d3d12-vrr-focus-only` was `int` under `OPT_BOOL` (bool
  pointer into an int field — worked by accident); now `bool`.
- Open: content rate during sustained GPU/decode overload still degrades
  via catch-up drops (by design — A/V sync); unknown whether the user's
  4K120 + ewa_lanczos/deband chain is GPU-marginal (their normal 144 Hz
  config carries MORE load with interpolation, so probably fine). Next
  profile should show repeat rows during holes; acceptance run still
  pending (user runs it when the display is idle).

## 2026-08-29 — Managed VRR: present pacer + timing-discontinuity contract

- **Bug 1 (original report, 120 fps video on 144 Hz VRR panel):** lua stats
  showed "estimated display refresh ~150-160 Hz" and VRR never engaged at
  the panel. Root cause: managed VRR presented with sync interval 0 +
  ALLOW_TEARING but had no pacer — interval-0 presents never block, the VO
  loop free-ran at ~900 presents/s, the panel stayed at 144 Hz, every
  "hold N vsyncs" correction collapsed into a burst, and the burst-anchored
  vsync samples averaged ~154 Hz. Fix: `mp_d3d12_vrr_pacer_slot()` in
  `video/out/d3d12/vrr.c` + `vrr_pace_present()` in the d3d12 context's
  `swap_buffers()` — one present per declared slot, anchored at engage,
  restarted after a fully missed slot (no catch-up bursts).
- **Bug 2 (second report, "estimated dies to 50 Hz"):** a ~610 ms pipeline
  stall re-anchored the paced grid; the multi-slot gap sample poisoned the
  core's 1000-sample vsync ring, `estimated_vsync_interval` degraded (16→32
  ms), and the scheduler collapsed to a num_vsyncs=0 drop storm (950 vo
  drops, 9.4 s recovery). Fix: new `vo_vsync_info.timing_discontinuity`
  flag; the d3d12 context raises it on every pacer (re)anchor and
  `update_vsync_timing_after_swap()` clears the sample ring and re-seeds
  from the current slot. While engaged, `get_vsync()` also reports
  `skipped_vsyncs=0 confirmed` (the declared grid is authoritative) and
  feeds the paced slot as `last_queue_display_time` (DXGI deadline math is
  garbage under tearing presents).
- Hardware smoke after the fix: panel follows the declared 119.969 Hz
  (measured 144→121-123), est locked at 8335.5 µs (jitter 0.04), 0
  mistimed. Unit tests extended (pacer grid/rate/discontinuity). Acceptance
  case `d3d12-vrr-presents-paced` added but NOT executed — see below.
- **Policy change (user request):** the agent no longer runs automated
  video/acceptance tests or benchmarks after builds — playback validation is
  manual (user) or explicitly requested. AGENTS.md "one gate" workflow
  replaced by build-only default; manual acceptance rules retained in
  AGENTS.md. Pending: user's manual 4K 120 fps verification of the pacer +
  discontinuity fix, and a fresh acceptance run when the display is idle
  (the 2026-08-25 gate predates the VRR feature).
