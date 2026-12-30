# D3D12 sync/timing model

## Summary

`video/out/d3d12/context.c` implements the display-sync feedback for
`--vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12` at
`--d3d12-sync-interval=1` (the only interval used by the acceptance gate).
It predicts display deadlines from DXGI frame statistics and projects stale
or missing timestamps onto a monotonic local present grid instead of falling
back to independent `mp_time_ns()` estimates, and reports a skipped vsync only
after a present delay is confirmed by DXGI counters. When managed VRR
presentation (`--d3d12-vrr`) is engaged, the same context owns a pacer that turns
the declared target rate into real present spacing, and the display-sync
clock tracks the declared grid instead of the DXGI mode-rate stream.

## Managed VRR presentation (verified 2026-08-30)

- Design (`video/out/d3d12/vrr.c`, state machine in `context.c`): a
  tear-capable swapchain presenting with sync interval 0 + ALLOW_TEARING
  makes a VRR panel follow mpv's presents. The missing piece is pacing:
  `mp_d3d12_vrr_target()` declares an m×video-rate target (see the multiple
  rule below; capped at 0.98× the reported refresh rate), the context reports
  it as the display rate
  (VOCTRL_GET_DISPLAY_FPS) so the scheduler places m whole vsync slots per
  video frame, and each slot presents once. Interpolation is suppressed
  while engaged (`vo_gpu_next`), and auto mode verifies engagement (see the next
  bullet) and reverts after 3 s of presents; `yes` mode stays engaged unverified. `auto` requests
  the managed path for every eligible cadence, including exact integer ratios
  such as 60 fps on 240 Hz: a driver-created variable clock still needs mpv's
  pacer to turn scheduler holds into real display slots. `auto` additionally
  requires an EDID adaptive-sync statement (`in.vrr_source ==
  MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC` with a usable numeric range, verified
  2026-12-20): that is the only pre-present evidence the panel follows a
  declared rate, and without it sync interval 0 tears on a fixed-rate display
  until the 3 s verification gives up. A numeric floor alone is NOT evidence:
  the parser's 0xfd fallback states the *mode* range, which fixed-refresh
  panels carry too, so the old `vrr_floor > 0` gate could enable tearing
  before confirmation reverted. A DisplayID 2.0 Adaptive-Sync block is
  detected but unparsed (`MP_EDID_VRR_SOURCE_DISPLAYID`) and refused the same
  way. `yes` bypasses the requirement for VRR-capable setups that forward no
  parseable range; the refusal is logged once per monitor identity per
  session (a bitmask over the identity table, so A->B->A does not re-warn),
  naming the monitor and the range source (`D3D12 VRR: auto not engaging,
  ... (monitor N, range X-Y Hz)`).
- **Verification measures vertical blanks (2026-12-27):** auto mode has to know whether the
  display follows. Measured on the 144 Hz G-SYNC Compatible display with 120 fps:
  - Following: `WaitForVBlank()` returns every 8.33 ms (p5 to p95: 7.8 to 8.4). DXGI's
    `SyncRefreshCount` and `SyncQPCTime` usually go on at that rate, but **can stop**: in
    one fullscreen run they stood still from 0.2 s after engaging, while `PresentCount`
    went on.
  - Not following: 6.945 ms, and the DXGI counters go on at 144 Hz with the presents
    sampled 2 frames later.
  So a missing DXGI measurement does not mean that the display does not follow. The old
  check (EMA of
  `dxgi_vsync.c` within 3 % of the target) passed only if the EMA happened to stop at the
  right value while it was drifting: "display locked at 123.358 Hz (target 119.880 Hz)" in
  an old log was that. `video/out/d3d12/vblank.c` waits for the blanks in a thread (MMCSS)
  while VRR is active. `mp_d3d12_vrr_intervals_add()` takes the median of a window (>= 500
  ms and 48 intervals), because a busy machine misses some of them.
  `mp_d3d12_vrr_evidence_window()` judges it: three windows at the nominal rate (3 %)
  refuse the display, two at the target or any other lower rate confirm it, no window for
  3 s reverts, as it can't be verified.
  - The frame statistics are still used for the simulated display, and while a monitor is
    blocked (Present(1), where they work). Two variable windows lift the block
    (`vrr_retry_check()`, at most 3 times without a confirmation).
  - `mp_d3d12_vrr_confirmed()` accepted 144 Hz for a target of 141 Hz (n == 1 within
    3 %). It has to be closer to the target than to the nominal rate now.
  - Logs: `display locked at` (target reached), `display follows the presents, measured X
    Hz` (below the target because of missed slots), and every 2 s `the display refreshes
    at X Hz (...), DXGI counted N refreshes for M presents`.
  - `IDXGISwapChainMedia` (composition mode) is not available for D3D12 swapchains here
    (E_NOINTERFACE).
  - Tests: `test_evidence`, `test_vblank_intervals` in `test/d3d12_vrr.c`, `test_busy` in
    `test/display_sim.c`.
- **Open: windowed mode sometimes does not follow (2026-12-27):** reported with full CPU
  load by compilers. From 17:04 to 17:10 it was reproduced in each windowed run (6.945 ms,
  focused, 8 us mean pacing error, also with `--d3d12-vrr=yes`, at 10 % CPU, and with the
  build of 2026-12-20), while fullscreen followed. From 17:30 on it did not happen
  anymore, with the same binary settings and window size. So it is a state outside of mpv.
  - Excluded as the only cause (all followed at 120 Hz, windowed, 6 s each): 32 busy
    threads, with `yes` and `auto`; a small window that repaints beside or above mpv; the
    taskbar monitor; mouse movement; the older installed mpv.conf; Paint; Brave with an
    animated page and a new profile behind mpv.
  - Open during the failures, but not later: Brave with the user's tabs, ChatGPT, Epic
    launcher, a window of Arke, unit tests of other projects. Not tested, and unverified.
  - A second mpv that presents beside it makes the intervals uneven (p5 to p95: 6.9 to
    10 ms instead of 7.8 to 8.4), but the display still follows.
  - A refused display stayed blocked until focus or mode change, also if the cause was gone.
    Timed retries limit that now (next bullet). They don't fix the cause.
  - Read without finding a reason: swapchain creation and `Present` in libplacebo
    (FLIP_DISCARD, ALLOW_TEARING, matching flags); failing and working runs had the same
    options and pacing. Not tested: `DXGI_SCALING_NONE`, and D3D11 while it happens.
- **Debug build that stops when VRR is refused (2026-12-27):** set `MP_D3D12_VRR_REPORT` to 1
  in `video/out/d3d12/vrr_report.h`, build, and set it back (the test `vrr-report` fails
  while it is 1). `auto` then writes `vrr-report-ok.txt` next to `mpv.exe` when the display
  follows (once per start, overwritten), and `vrr-report-REFUSED-<time>.txt` when it does
  not or stops to. No options or log file are needed: replace `mpv.exe` and use it.
  After that it shows a message and quits with code 4. It does not fall back or retry.
  Contents: messages of the VO, DXGI counters of the last 512 presents, swapchain, visible windows from front to
  back, vertical blanks, DWM timing, CPU and GPU usage per process, display modes. Compare
  the two files. No window titles or paths, but names of processes: don't publish them.
  `vrr-events.log` (appended, `vrr_events.c`) lists each change of the foreground window with
  its program, and of the state of VRR, focus and pause in mpv. A lost focus is only
  recorded there, as VRR is switched off on purpose then. The end of a report has the same
  events relative to its start: check there that VRR stayed on while the vertical blanks
  were measured. The user's first "ok" report was measured after a click on another window.
- **Timed retries (2026-12-27):** `mp_d3d12_vrr_block()` stores when the next attempt is due:
  10 s, doubled per failure in a row with the same signature, at most 10 min.
  `vrr_retry_check()` lifts the block with `mp_d3d12_vrr_blocked_reopen()`, which keeps the
  count; a focus or rate change (`mp_d3d12_vrr_blocked_transition()`) and a confirmation
  reset it. Each failed attempt presents with sync interval 0 for about 3 s, so don't
  shorten the intervals. Only the first failure is a warning. Test: `test_timed_retry`.
  - Not covered: a display that stops following *after* it was confirmed.
    `vrr_confirm_check()` returns early then, and VRR stays on.
- **Late presents get back to the grid gradually (2026-12-27):** the pacer returned to its
  phase with the next present, so half a slot late meant 80 Hz and then 240 Hz (or the
  maximum of the panel) at a target of 120 Hz. `mp_d3d12_vrr_pacer_min_gap()` keeps at
  least 80 % of a slot, and at least one scanout, between two presents. Slots and phase stay
  the same, so this neither loses presents nor accumulates delay. Managed VRR only: a
  fixed display shows late frames at its own refreshes.
- **CPU load and thread priorities (2026-12-27):** measured with a small program (no mpv)
  on 16 processors, 48 busy normal-priority threads. The paced VO thread is fine
  (MMCSS `Playback`, timer wake-up late by 0.67 ms at most, covered by the spin margin). A
  normal-priority thread that it wakes up, like the player core or the decoder, needed
  3.9 ms (p95) and up to 5.7 ms, more than 1.5 ms in 188 of 480 cases. Above normal: 0.008
  ms at most. MMCSS for that thread was worse than normal priority with 16 busy
  threads. Hence `priority=abovenormal` in the shipped configuration (process-wide, so it
  includes decoder, demuxer and driver threads); the compiled-in default stays vanilla.
- **A refused auto attempt returns through a synchronized settling timeline
  (2026-08-30):** after three seconds without confirmation, the context removes
  ALLOW_TEARING and resumes the configured synchronized interval (normally
  `Present(1)`). A 100 Hz -> fixed-mode handoff initially exposed a critical
  trap: DXGI continued measuring the panel near 100 Hz while the fallback had
  already selected divisor 2, so multiplying that transitional physical sample
  produced an accidental 50 Hz logical clock, followed by 36 mistimed and 30
  dropped frames in about half a second. The fallback now preserves the old
  declared target during settling and reports a monotonic logical timeline from
  actual Present submission QPC timestamps. DXGI remains the physical lock
  detector only; missing, disjoint, or rejected DXGI samples cannot interrupt
  the logical feedback. Once the nominal panel rate remains within 2 % for 500
  ms (or after a bounded 3 s settle timeout), the scheduler adopts the lowest
  whole-vblank grid at or above the failed target (for example 120 Hz on a
  240 Hz mode, seeded from the settled measured refresh rate to avoid crystal
  drift) while `Present(1)` remains the no-tearing authority. If no reduced
  whole-vblank divisor fits (divisor 1, for example 120 Hz on 144 Hz or 200 Hz
  on 240 Hz), `mp_d3d12_vrr_fixed_rate()` returns 0 (updated 2026-12-25) so
  playback returns to the native physical display grid with regular
  interpolation instead of pacing `Present(1)` off-grid with pulldown judder.
  Focus-loss transitions (`fixed_hold = true`) also settle through
  `vrr_finish_fixed_settle()` and clear the temporary bridge completely once
  the physical rate stabilizes (or times out), restoring physical-rate
  interpolation and `can_skip_vsyncs` while unfocused. That synchronized logical grid still needs its own
  rate limiter: an intermediate build trusted `Present(1)` to pace a declared
  100 Hz fallback, but the 32 s acceptance clip then ran at 191.52 presents/s
  and ended in 10.72 s. The fixed fallback now paces every submission at its
  exposed rate. Renderer overruns split its logical feedback sequence instead
  of claiming that the continuously scanning fixed panel skipped a physical
  vblank; buffering gaps likewise restart the sequence instead of inventing
  hundreds of missed slots. The failed physical display/focus
  signature stays blocked (until a timed retry) across video, codec, playlist and VFR-rate changes;
  those changes only retarget the synchronized fallback. Focus or display-mode
  movement on the blocked monitor itself permits one fresh `auto` attempt
  (the entry is cleared; a failure re-blocks). Blocks are kept PER MONITOR
  (`mp_d3d12_vrr_blocked_set`, 2026-12-20 review round): a single slot was
  defeatable by A->B->A monitor oscillation, which granted a fresh bounded
  attempt on every visit; now visiting B never clears A's entry, and a known
  identity also consults a dedicated unknown-identity slot (failures recorded
  while the identity was unknown block any matching rate/focus signature -
  conservative, can over-block same-rate monitors, never under-blocks).
  `mp_d3d12_vrr_blocked_clear_monitor()` clears only the current monitor's
  entry when its rate/focus changed; an explicit off/on cycle or a switch to
  `yes` clears the whole set. A managed/fixed clock switch also
  rescales the remaining repeats of the current and already queued frames onto
  the new grid while preserving their wall-clock lifetime. The player then
  rebases raw audio/video timing to the pre-switch A/V phase. After file and
  seek restarts it ignores one measurement instead (`player/av_phase.h`,
  `test/av_phase.c`). Without both steps, the transition
  produced either one dropped frame at depth 2 or a 13-slot held frame at depth
  6. Fixed logical feedback adds only the next physical vblank as scanout lead:
  the configured swapchain depth is a maximum, not a full queue when the panel
  consumes faster than the fallback submits. `yes` remains explicitly
  unverified and clears an earlier auto block.
- **The multiple must clear the panel's VRR floor, not just double
  (2026-08-29):** the declared grid is only the panel's *refresh* grid while
  the target is above the panel's VRR floor; below it the panel runs driver
  LFC and refreshes 2-3x per declared slot at an arbitrary phase. Plain
  doubling did not achieve that - 24 fps doubled is 48 Hz, sitting exactly
  *on* the typical 48 Hz floor, the worst place (LFC hysteresis plus the
  low-rate flicker region the doubling was meant to escape). No Windows API
  reports the floor, but LFC needs `max >= 2 x min` to work at all, so every
  LFC-capable display has its floor at or below half its maximum
  (`MP_D3D12_VRR_FLOOR_RATIO`). `vrr_multiple()` now takes the *smallest*
  multiple that satisfies every floor - half the refresh rate, the
  doubling minimum, and `--d3d12-vrr-min-rate` - so the present rate does not
  run away either (24 fps on 240 Hz declares 120 Hz, not the 216 Hz the
  largest fitting multiple would give). The 0.98× cap still wins over all of
  them: a rate the panel cannot scan is not a usable target. The preference
  is clamped to the cap before the integer conversion (2026-08-30,
  `f3b98c63f4`): an absurd `--d3d12-vrr-min-rate` previously overflowed the
  cast and silently engaged at the bare video rate; now it takes the largest
  whole multiple that fits (`test_min_rate_overflow`).
- **The display-sync gate is debounced (2026-08-29):** whether the core places
  frames on a vsync grid is a *mode*, but the signal reaching the VO
  (`vo_frame.display_synced`) is per frame and legitimately goes false for a
  frame or two around a seek. The first version acted on a single frame and
  cost a full disengage/re-engage cycle mid-seek - field log 16-28-37: seek
  reset at 15.273 s, `D3D12 VRR: disengaged (display sync is off)` at 15.274,
  re-engaged at 15.282, i.e. the present mode switched twice, the estimator
  was reset, interpolation was un- and re-suppressed, the declared rate went
  119.969 -> 143.963 -> 119.969 through the core, and auto mode restarted its
  3 s confirmation window, all for an 8 ms transient.
  `mp_d3d12_vrr_sync_update()` (pure, unit-tested) answers "synced"
  immediately but only drops it after `MP_D3D12_VRR_UNSYNCED_FRAMES`
  consecutive frames without display sync; `-1` ("nothing queued", an
  out-of-band redraw) is not an observation and neither confirms nor denies.
- **Managed VRR uses source-derived per-frame cadence (2026-08-30):** the
  player copies each frame's playback-speed-adjusted source duration before
  display-resample snaps it to the current output grid. The D3D12 context
  samples that duration once per unique `frame_id`, not once per repeated
  present, then uses a nine-frame trimmed duration mean and a three-frame
  stability gate. This avoids feeding the old declared grid back into the new
  target and lets fixed, fractional and VFR streams retarget without walking
  through every mixed-window average. Invalid or non-finite timing metadata
  fails closed to synchronized presentation.
- **Managed VRR requires display sync (2026-08-29):** the declared rate only
  becomes real because the scheduler places m whole vsync slots per video
  frame on it. With `--video-sync=audio` nothing consumes it - the pacer is a
  no-op (presents already arrive m slots apart), the core ignores the
  reported slot timing because `expecting_vsync` is false, and the declared
  rate is left standing as a display-rate report m times the truth. In
  practice engagement is already impossible there, because
  `frame->source_frame_duration` (the target's video-rate input) is only
  produced by `handle_display_sync_frame()` - but a *runtime* switch away
  from display sync must still clear the filter rather than keep a stale
  target alive.
  `vo_get_display_synced()` (tri-state: 1/0/-1 for "nothing queued", so an
  out-of-band redraw cannot flap the state machine) now feeds the decision
  and invalidates the source-rate filter.
- **The pacer's restart horizon is wall time, not slots (2026-08-29):** what
  it measures is a panel property - a VRR display self-refreshes at its own
  floor while it waits for a present, so after ~100 ms it has scanned several
  frames on its own and the grid's phase means nothing. As a slot count the
  same constant restarted after 50 ms at a declared 240 Hz and only after
  250 ms at 48 Hz, i.e. threw away the core's whole vsync sample ring most
  eagerly exactly where the slots are shortest.
  `mp_d3d12_vrr_pacer_restart_qpc()` derives it (`MP_D3D12_VRR_PACER_RESTART_NS`,
  floored at `MP_D3D12_VRR_PACER_RESTART_MIN_SLOTS` slots) and the pacer takes
  it as a parameter, so the pure function stays free of any QPC-frequency
  knowledge.
- **The confirmation must not accept the panel's own nominal rate
  (2026-08-29):** an LFC multiple that lands on the pre-engage refresh rate
  is exactly what a display that ignores us measures, so it is no evidence
  at all - and tear-presenting at an exact divisor of a *fixed* grid parks a
  stationary tear line on the screen. `mp_d3d12_vrr_confirmed()` therefore
  takes the panel's nominal rate and rejects `n >= 2` matches that coincide
  with it. `n == 1` stays unconditional: the target is always below 0.98 ×
  nominal, so measuring the target itself can never be the untouched panel.
  This is reachable in `auto` at any eligible cadence; for example, a fixed
  240 Hz display ignoring a declared 120 Hz target measures exactly 2 × the
  target and must not be accepted as following.
- **`--display-fps-override` and managed VRR are mutually exclusive
  (2026-08-29):** `vo.c: update_display_fps()` prefers the override over the
  reported rate, so the declared grid never reaches the scheduler - it would
  place its vsync slots on the overridden rate while the pacer presents on
  the declared one, and playback would run at `declared/override` of its
  real speed (60 fps content, declared 120, override 144 → 50 fps). The gate
  lives in `mp_d3d12_vrr_target()` (`in->fps_override`), so it is unit
  tested, appears in the "not engaging" trace, and also disengages a running
  session when the option is set at runtime. Acceptance case
  `d3d12-vrr-fps-override-gate`.
- **Pausing suspends mpv's managed VRR request (rechecked 2026-10-29):** a
  paused VRR window can leave the panel at its refresh floor. `paused` is a
  gate in `mp_d3d12_vrr_target()` fed by
  `vo_get_paused()`. The subtlety is that the decision is made in the
  per-present state machine and a paused player may never present again, so
  `VOCTRL_PAUSE` in `vo_gpu_next.c` forces one redraw while
  `vo_get_vrr_active()` - the same mechanism interpolation already used there.
  Engage/disengage log at verbose for this transition (`vrr.paused_off`),
  because frame stepping toggles pause once per keypress. Acceptance:
  `d3d12-vrr-pause-suspend`, which asserts the `display-vrr-active` property
  across the transition and pins the engage -> pause -> engage order. It
  verifies mpv state, not the physical refresh rate or driver VRR state.
  `vrr_switch_present_mode(false)` restores the configured sync interval
  (normally 1, but it can explicitly be 0); libplacebo omits
  `DXGI_PRESENT_ALLOW_TEARING` at nonzero intervals. This does not constitute
  a driver-level VRR disable operation, and it is not what keeps a paused
  panel off its floor.
- **Root cause of the low paused refresh, and paused refresh (2026-10-29):**
  a VRR panel refreshes when a frame arrives, also at Present(1) -
  driver windowed VRR (NVIDIA "G-SYNC Compatible" windowed mode included)
  follows the window's presents with or without tearing. Display-sync
  playback presents on every refresh (repeats included), which holds the panel
  at its maximum rate even with `--d3d12-vrr=no`. A paused player stops
  presenting entirely (`vo.c` only redraws on request), so the panel self-
  refreshes at its floor. OSC redraws while paused raise it, which is the same
  mechanism. Fix: `--d3d12-vrr-pause-refresh=auto|yes|no` (default auto,
  shipped in `etc/mpv-d3d12.conf` and the acceptance manifest). The gate is
  `mp_d3d12_pause_refresh()` in `vrr.c` (unit test
  `test_pause_refresh_gate`): never at sync interval 0 (nothing would pace
  it) or minimized; `yes` otherwise; `auto` additionally needs a window with
  focus (windowed driver VRR follows the foreground app) and an EDID-stated
  VRR range (the range-limits descriptor that fixed-refresh panels also carry
  counts, so auto also runs on some non-VRR displays - harmless, cheap). The
  d3d12 context answers the generic `VOCTRL_GET_PAUSED_REFRESH` (logs the
  decision on change: `D3D12 paused refresh: ... (mode=... focused=...
  vrr_range=...)`). `vo.c`'s loop asks on every idle iteration while paused
  and replaces the idle wait with `paused_refresh_present()`: `do_redraw(vo,
  true)` marks the frame `repeat` (`redraw` only if an OSD redraw request is
  pending, so `--blend-subtitles` overlays are not re-rendered per refresh).
  Pacing is flip-queue back-pressure (`sw_start_frame` waits on the frame
  latency waitable), not a timer; a half-vsync floor only bounds a failing
  swapchain. Only frames with `hasframe_rendered` qualify (no re-presenting
  between a seek reset and the next decoded frame). It runs after the
  `wakeup_on_done` handling so a core waiting for frame completion is still
  woken. Trade-offs: the flip queue fills to `--swapchain-depth` (6 shipped),
  so paused OSD changes/frame steps show with playback latency instead of
  ~1 refresh; on resume the first new frame queues behind those re-presents
  (the same occupancy as steady playback). Cost per re-present: the
  renderer's cached single frame (`cache_frame` includes `p->paused`) plus
  OSD and output pass. `vo/gpu-next=v` logs `Paused refresh: stopped after N
  presents in S s (X Hz, display Y Hz)` on resume - X is the cadence the panel
  followed. Acceptance: `d3d12-pause-refresh-state`
  (yes; order and counts only, the pacing is in `test/paused_refresh.c`) and `d3d12-pause-refresh-off` (no),
  both driven by `TOOLS/lua/d3d12-pause-refresh.lua`. **Stale-risk:** physical
  panel cadence on the user's NVIDIA G-SYNC Compatible monitor is not yet
  verified by the user.
- **Rejected alternatives for the paused floor (2026-10-29):**
  Public vendor APIs were investigated, but are excluded for this feature:
  [NVIDIA NVAPI](https://github.com/NVIDIA/nvapi/blob/main/nvapi.h)
  exposes `NvAPI_DISP_SetAdaptiveSyncData` with `bDisableAdaptiveSync`, and
  [AMD ADLX](https://gpuopen.com/manuals/adlx/adlx-sdk-references/adlx-interfaces/display/iadlxdisplayfreesync/setenabled/)
  exposes `IADLXDisplayFreeSync::SetEnabled`. These target a display, not a
  swapchain. A direct NVIDIA driver probe on 2026-10-29 successfully set the
  disable flag, and an independent process read the same flag: the state is
  shared across processes on this system. The original reported enable,
  frame-splitting and interval settings were restored and confirmed by a fresh
  query. This tested API state only, not physical panel cadence. The user
  explicitly excludes turning VRR off in the driver on pause; do not integrate
  display-wide switches or driver-profile rewrites for this feature.
  Neither vendor API is integrated. No per-swapchain API that disables
  driver VRR exists, and none is needed: presenting at the refresh rate is
  what fixes the symptom. The swapchain creation flag
  `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` cannot be changed with
  `ResizeBuffers` ([Microsoft reference](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/ne-dxgi-dxgi_swap_chain_flag)),
  and recreating the swapchain without it would not help either (G-SYNC runs
  with V-Sync on). D3D12 has no blt-model swapchain to fall back to. Raising
  OSC frequency only covers active OSC redraws. Do not treat changing
  Present flags or `display-vrr-active=no` as proof that the physical panel
  left its floor.
- **The multiple rule uses the panel's stated VRR floor (2026-08-29):** the
  `FLOOR_RATIO 0.5` guess assumes `max >= 2 x min`, which is exactly what a
  display too narrow for LFC does not satisfy - 24 fps on a 50-75 Hz panel
  declared 48 Hz, under its floor. The floor is not unknowable: the monitor
  states it in its EDID. `video/out/win32/edid.c` (pure, unit tested in
  `test/w32_edid.c`) parses the AMD FreeSync VSDB versions 1-3, the HDMI Forum
  VSDB and the base Display Range Limits descriptor, preferring the
  adaptive-sync blocks and the highest floor among them, and reports *where*
  the range came from (`enum mp_edid_vrr_source`: none / range-limits /
  cta-adaptive-sync / displayid) so consumers can tell an adaptive-sync
  statement from a mere mode range (2026-12-20). AMD versions 1/2
  carry feature flags before their one-byte minimum/maximum; version 3 keeps
  that minimum and moves the maximum to its extended 10/12-bit field. The
  PG32UCDP fixture pins 92-240 Hz and prevents the former one-byte offset
  mistake from silently falling back to the base range. The 1.4 range-limits
  offset flags are applied as a pair (2026-08-30): a lone minimum flag
  cannot occur in a valid range (min <= max forces the maximum flag along),
  so it is treated as a sloppy encoder and ignored rather than manufacturing
  an inverted range - the kernel's honor-each-bit model is equivalent on
  every sane range and worse on the sloppy one, so do not switch. `displayconfig.c`
  finds the blob through
  the monitor's device interface path under
  `SYSTEM\CurrentControlSet\Enum\...\Device Parameters`; `w32_common.c`
  caches it per monitor in one `atomic_ullong` (packed millihertz range ends +
  source + monitor identity, so range, source and monitor can never be read
  from different monitors) and answers `VOCTRL_GET_DISPLAY_VRR_RANGE` without
  a dispatch hop, like `focused`. Pack/unpack and the identity table are pure
  helpers in `video/out/win32/vrr_snapshot.c` (unit tested in
  `test/w32_vrr_snapshot.c`: 20-bit mHz boundaries, validate-before-cast for
  NaN/Inf/huge/negative rates, 4-bit source and 20-bit monitor clamping,
  packed-zero behavior, identity stability). The monitor identity is a
  session-scoped index over identity keys (2026-12-20 review round): the
  displayconfig device interface path when available - stable across GDI
  device-name reassignment within a session - falling back to the GDI device
  name, whose within-session reassignment on hotplug/topology changes can
  alias two physical monitors or strip one of its identity (documented
  caveat; a monitor re-enumerating with a new path gets a new identity and
  does not inherit blocks). Engagement also does not carry across monitors:
  `mp_d3d12_vrr_display_changed()` disengages when the engage-time monitor
  identity differs from the current one (2026-12-20 review round), so a
  second same-rate CTA monitor is re-verified from scratch instead of
  inheriting the first monitor's confirmed state.
  `vrr_multiple()` is now cap-and-floor as *hard* constraints with everything
  else (`FLOOR_MARGIN`, the doubling minimum, `--d3d12-vrr-min-rate`, the
  guess) as preferences that yield to the cap; when the hard constraints leave
  no multiple, it returns 0 and VRR declines rather than declaring a rate
  outside the panel's range. Common cases are unchanged (60/144 -> 120,
  24/144 -> 72, 120/144 -> 120). The DisplayID 2.0 Adaptive-Sync data block
  (tag 0x2b in a 0x70 extension, layout per VESA DisplayID 2.0 / the kernel's
  drm_displayid.c iterator) is detected - structure checksum validated, data
  blocks walked - but not parsed (2026-12-20): a display stating its range
  only there reports source `displayid` with the 0xfd numbers as fallback,
  auto refuses and the refusal log directs to `--d3d12-vrr=yes`; `yes` and
  pause-refresh keep using the numeric range exactly as before.
- **The pacing wait spins out its last stretch (2026-08-29):** under VRR the
  panel refreshes when the present arrives, so the wake-up jitter of
  `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` (a few hundred microseconds) is
  refresh-rate jitter one-for-one - the field symptom was a monitor OSD
  reading 117-122 Hz on a declared 120 Hz grid, which is +-0.2 ms on an
  8.33 ms slot. `vrr_sleep_until()` sleeps to a margin short of the slot and
  busy-waits the rest; `mp_d3d12_vrr_spin_update()` (pure, unit tested) tracks
  the timer's observed overshoot as a decayed maximum clamped to
  [50 us, min(1.5 ms, slot/4)], so the margin is as small as the machine
  allows and bounded in CPU. A rate-limited `D3D12 VRR pacing:` verbose line
  reports mean/max `|present - slot|` and the current margin - read that
  before blaming the panel.
- **The physical refresh rate is tracked separately (2026-08-29):** while
  engaged the context answers VOCTRL_GET_DISPLAY_FPS with its declared
  target, so `vo_get_display_fps()` can no longer report the panel. The
  intercept now runs *after* `vo_w32_control()` and caches the real answer in
  `vrr.real_display_rate`. Two things need it: the state machine disengages
  when the panel's rate moves by >= 0.5 Hz (window dragged to another
  display, mode change - the frozen `display_rate` and the multiple built
  from it are then both wrong), and the vsync estimator gets the physical
  rate as its nominal instead of the declared one.
- **A same-display resize keeps managed VRR engaged (2026-08-29):**
  `ResizeBuffers` invalidates presentation timestamps, not the tearing flag
  or Present interval. The D3D12 context therefore resets the pacer, DXGI
  estimator, confirmation samples and core timing history while retaining
  sync interval 0. Falling through fixed presentation for every resize also
  re-enabled interpolation and could compile a different render path while
  the window was still changing size, producing transition-only unfilled
  slots. A monitor move still emits `VO_EVENT_WIN_STATE`; its newly queried
  physical rate triggers the existing full disengage when it differs from
  the engage-time rate.
- **A minimized window suspends managed VRR (2026-08-30):** focus-only can be
  disabled, but a minimized flip-model swapchain is still occluded and cannot
  sustain the declared cadence. Keeping the pacer active there recorded a
  repeatable unfilled slot around minimize/restore. Minimized state is now an
  explicit, unit-tested eligibility gate; restore re-engages on a fresh grid.
  DXGI frame statistics are not accepted while occluded either: their
  irregular callbacks (or wall-clock fallbacks when absent) are timing
  discontinuities, not a 240 Hz presentation stream. Restored buffers and DWM
  callbacks remain bursty briefly, so feedback stays discontinuous for a
  bounded 300 ms and the estimator/core history are re-armed after that
  settle window. Strict skip reporting is unchanged outside the transition.
- **Failing frame statistics are one discontinuity, not one per present (2026-12-30):**
  on the fixed grid `mp_dxgi_deadline_lost()` reports it once and drops the deadline.
  The player then uses the time of the present, and the next deadline starts a new
  timeline. A single failure without a reset changes nothing. Test: `test/dxgi_vsync.c`.
- **Without a present there is no back-pressure (2026-12-30):** `flip_page()` waits until
  one refresh after the last flip then (`vo_frame_no_present_until()`). `swap_buffers()`
  is still called if the backend's `start_frame()` refused, as Wayland waits in it; it is
  not if the swapchain failed after that, or something unrendered would be presented.
- **Present pacing is mandatory, not optional** (2026-08-29): a
  sync-interval-0 present never blocks, and the fixed-rate loop's pacing
  (DXGI blocking at the flip queue) disappears. Without the pacer the VO
  loop free-runs at render speed (~900 presents/s in the field log), the
  panel stays at its maximum refresh rate (it cannot follow bursts), every
  "hold for N vsyncs" correction collapses into a few ms of repeated
  presents, and the A/V correction loop never converges (525 mistimed
  frames in a 5.3 s session). `vrr_pace_present()` in `swap_buffers()`
  spaces presents on the declared grid: one present per slot, anchored at
  the first present after engage/retarget, exact long-term rate (each slot
  recomputed from the origin, no per-slot rounding drift). A late present
  goes out immediately and rejoins the grid on its original phase, dropping
  the slots that elapsed, so a stall can never burst catch-up presents and
  an overrun can never shift the timeline (see the phase bullet below).
  Implemented in `mp_d3d12_vrr_pacer_slot()` (pure, unit-tested in
  `test/d3d12_vrr.c`).
- **Grid restarts are timing discontinuities, not samples** (2026-08-29):
  the pacer raises `jumped` on an anchor (engage/retarget) or a restart
  after a real break in playback - not on an overrun, which keeps its
  phase and is reported as skipped slots instead; `get_vsync()` surfaces it
  as the `vo_vsync_info.timing_discontinuity` flag, and
  `update_vsync_timing_after_swap()` (vo.c) answers by clearing the core's
  vsync-sample ring, drop_point and base_vsync, re-seeding from the current
  slot. Without this, a single stall gap enters the ring as a multi-slot
  sample: the estimated-display-fps average is poisoned for the whole ring
  depth (~1000 samples), and if the polluted samples ever become uniform
  (drop-phase presents at 2-slot gaps), `check_estimated_display_fps()`
  adopts the halved rate and the scheduler collapses to num_vsyncs=0 storm
  ("estimated display refresh dies to 50 Hz", 950 drops in the field log).
- While engaged, `get_vsync()` reports the paced slot as
  `last_queue_display_time` (the DXGI deadline arithmetic assumes the fixed
  mode grid and produces garbage under tearing presents —
  PresentRefreshCount even moves backwards), and reports
  the number of declared slots that went unfilled since the previously
  reported present as `skipped_vsyncs` (see the bullet below; this used to
  be hardcoded to 0). `info->vsync_duration` keeps
  carrying the DXGI-measured stream — that is the auto-mode verification
  signal and the profiler's `measured_hz`.
- **Late presents never tear (2026-12-23):** pacing controls when `Present()` is
  called, but DXGI flips only once the rendering is finished, too. With the GPU
  behind, sync interval 0 + ALLOW_TEARING therefore flips on the *GPU's* clock:
  into the scanout of the previous frame while a backlog drains, or into one of the
  refreshes the panel does by itself below its floor (LFC). Reported as "judder
  that resembles tearing" at 100 % GPU load. `mp_d3d12_vrr_may_tear()` allows
  tearing only for a present that is finished (`pl_d3d12_swapchain_frame_done()`,
  our libplacebo fork), exactly one slot after the previous one, and certain to
  find the previous scanout done; `vrr_present_mode()` presents everything else
  with interval 1. On an idle panel that flips just as early (windowed driver VRR
  follows Present(1), see the pause notes). The scanout bound is conservative, so
  a few more presents stay synchronized after an overrun: 11 at 120 Hz on a 144 Hz
  panel. The `D3D12 VRR pacing:` line counts them.
- **The GPU backlog is limited to 25 ms (2026-12-23):** `limit_gpu_backlog()` waits
  for frames presented longer ago than `MP_D3D12_VRR_MAX_BACKLOG_NS`, in both paced
  modes. Without it the VO only noticed an overload once the swapchain was full (90
  to 190 ms of hidden delay at depth 6 in a model of the pipeline). A limit of one
  frame was rejected: with 120 fps content it turned every short GPU spike into
  dropped frames that catching up avoids.
- **Skipped vsyncs count as repeats (2026-12-23):** `vo_frame_absorb_slots()`
  (`video/out/frame_slots.h`, all backends with confirmed skips, so D3D12 and
  D3D11) takes confirmed skips off the remaining repeats of the current frame.
  Before, they pushed the video back until the A/V difference passed 20 ms and
  the player dropped a whole frame.
- **Late mode at a sustained overload (2026-12-23):** see the section below.
- **`grid_repeat` was wrong and is gone (2026-08-29, reverted the same
  night):** the idea was that a supply hole idles a VRR panel (it refreshes
  per present) the way a fixed-rate panel never does, so the vo thread
  re-presented the last frame on the paced grid. It made things worse and is
  not needed: a VRR panel holds the last frame and self-refreshes/LFCs during
  a hole, so a repeat adds no information, while it *does* cost a full
  `do_redraw` (measured 1.5-2.8 ms average, spikes to 33 ms) and one declared
  slot. Worse, the gate read `in->prev_vsync`, which `do_redraw` never
  updates, so once a hole exceeded two slots the repeats free-ran at the
  declared rate and every real frame queued behind one landed a slot late -
  the field log ended at 81 repeats/s against 5 real frames/s. Do not
  reintroduce it.
- **The pacer keeps its phase across overruns; only a real break restarts it
  (2026-08-29):** `mp_d3d12_vrr_pacer_slot()` used to re-anchor the grid
  (`base = now`) whenever a present arrived a whole slot late. The pacer is a
  one-sided rate limiter (a present is never earlier than its slot), so
  moving the origin makes every overrun permanent: the declared timeline
  shifts later, the video falls behind the audio a slot at a time, and the
  core pays it back by dropping a frame - which drains the queue and produces
  the next overrun. At m = 1 (120 fps content, 120 Hz declared, no spare slot
  anywhere) that loop never recovered. Now a late present goes out
  immediately and the grid resumes on its *original* phase, dropping the
  elapsed slots (no catch-up burst, which would collapse several declared
  slots into one panel refresh). Only a gap of
  `MP_D3D12_VRR_PACER_RESTART_SLOTS` (12, ~100 ms at 120 Hz) re-anchors and
  raises `jumped`. Regression coverage: `test_pacer_no_delay_accumulation`
  and the overrun block of `test_pacer_grid` in `test/d3d12_vrr.c` - against
  the old pacer the same run raised 100 spurious discontinuities, left 950
  on-time presents off the grid, and stretched a 2000-present run by 150
  slots instead of the 100 the overruns actually cost.
- **Unfilled slots are reported as skipped vsyncs (2026-08-29):**
  `get_vsync()` used to claim `skipped_vsyncs = 0` unconditionally ("the
  declared timeline is authoritative"). It is not: a slot is lost whenever
  the render loop overruns it or a redraw takes it, and claiming zero leaves
  the core's `base_vsync` a whole slot ahead of the panel with only
  `vsync_drift_smoothing` (diff/N/10 per frame, N ~ 1000) to walk it back.
  Until then the lost slot is indistinguishable from A/V drift and the core
  pays for it with a frame drop. The field log showed exactly that signature:
  735 mistimed frames, 0 vo-delayed. `get_vsync()` now counts the declared
  slots between the previously reported present and this one, which covers
  overruns and redraw-consumed slots alike, and reports them;
  `update_vsync_timing_after_swap()` in vo.c divides the interval sample by
  `skipped + 1` so a gap cannot poison the estimated refresh rate for the
  whole ring depth. Only a pacer restart still reports
  `timing_discontinuity` (and suppresses the skip count for that frame).
- **The skip count comes from grid indices, not wall time (2026-08-29):**
  the first version derived it from the present timestamps
  (`lrint((slot - prev_slot) / slot_qpc) - 1`). A present that overran its
  slot is deliberately *not* on the slot's timestamp - it goes out
  immediately - so the rounded difference invents one skip as soon as the
  overrun passes half a slot, i.e. exactly in the regime the count exists to
  describe. Each phantom skip costs a `vo-delayed`, re-anchors `base_vsync`
  onto the wrong present and shrinks the interval sample (vo.c divides by
  `skipped + 1`). `mp_d3d12_vrr_pacer_slot()` now leaves the consumed slot's
  grid index in `pacer.index` and the context differences those, which is
  exact in both the on-time and the late branch. `have_reported_slot` is
  cleared on a re-anchor because the indices restart with the grid.
  Regression: `test_pacer_slot_index` in `test/d3d12_vrr.c`.
- **`VOCTRL_GET_FOCUSED` is no longer a GUI-thread round trip (2026-08-29):**
  `update_vrr_state()` runs on every present and queried focus through
  `vo_w32_control()`, which dispatched synchronously to the win32 message
  thread - blocking the render loop for as long as the current window message
  took, 120+ times a second. `w32->focused` is now an `atomic_bool` answered
  directly in `vo_w32_control()`, and the context only asks at all when
  `--d3d12-vrr-focus-only` is set.
- The pacer wait uses one persistent
  `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` timer instead of `mp_sleep_ns()`,
  which creates and destroys a timer object and toggles the global system
  timer resolution (`NtSetTimerResolution`) on every call - a kernel round
  trip per present, on the very thread whose jitter the pacing exists to
  remove.
- `d3d12-vrr-focus-only` was declared `int` with `OPT_BOOL` typing (bool
  pointer into an int field) - worked by accident on little-endian zeroed
  memory; fixed to `bool` (2026-08-29).
- Field signature of a healthy engagement: `D3D12 display sync: measured
  X Hz (reported Y Hz)` converges from 144 to the declared rate within ~1 s
  (the panel follows), perfprofiling `est_interval` locks to exactly the
  declared slot (stddev ~20 µs), presents/s ≈ target, mistimed/delayed → 0
  after warmup. An engaged-but-not-following panel (driver VRR off) keeps
  `measured_hz` at the mode rate: in auto mode that reverts after 3 s; in
  yes mode it is the accepted "unverified" tear presentation.
- `perfprofiling` `lqdt_lead` shows small negative values while engaged
  (the slot is consumed at present time, so the lead is ~-1 ms) and the
  summary line shows "(no samples)" because the aggregator drops negatives
  — expected, not a fault; the per-frame TSV column still records it.
- The `d3d12-vrr-presents-paced` acceptance case (WARP-capable) guards the
  pacing: it requires the overlay's per-second sync line to show the
  estimated rate converged onto the declared nominal rate (2 %) with
  jitter ≤ 0.05 while VRR is on. Free-running presents fail it.

## Dynamic refresh rate of Windows 11 (2026-12-30)

- **What Windows does:** `QueryDisplayConfig()`, GDI and DWM report 60 Hz. The signal has the
  maximum rate, and VRR lowers it. Only `QDC_VIRTUAL_REFRESH_RATE_AWARE` (0x40) shows this:
  path flag `BOOST_REFRESH_RATE` (0x10, also set while idle), path rate 60, signal 143.963.
- **Measured with a small flip model program (no mpv), 144 Hz display, RTX 5070:**
  - For the first 100 to 300 ms the compositor shows the window: `Present(1)` waits for
    60 Hz. Then it is shown directly, and the display follows its presents.
  - Unpaced `Present(1)` returns 216 times per second then (3 presents per 2 refreshes),
    144 with a frame latency of 1. `SyncRefreshCount` stops or jumps. `Present(2)` stays
    at 30 per second.
  - Presents paced at 60, 72, 96 or 120 Hz are followed exactly, with sync interval 0 and 1.
  - Mouse input makes DWM raise its rate to 120 Hz. The program then only sees every second
    refresh, in the statistics and in `WaitForVBlank()`.
  - `DCompositionBoostCompositorClock()` changes neither the reported rate nor
    `WaitForVBlank()`, and does not make `Present(1)` wait. So it is no solution.
- **Solution:** `mp_w32_displayconfig_get_dynamic_rate()` detects it, and
  `struct voctrl_vrr_range` carries both rates. `real_display_rate` is the maximum, so
  managed VRR engages as without this setting. Whenever it is not active,
  `set_dynamic_rate()` paces at the reported rate, through the path of the synchronized
  fallback (`fixed_rate` with `fixed_dynamic`). The settling and divisor logic is skipped:
  the display does not return to a fixed rate.
- Only with display sync: with `--video-sync=audio` the frames have their own times, and
  pacing would only limit the frame rate.
- `mp_d3d12_vrr_evidence_dynamic()`: the reported rate means that the compositor shows the
  frames, unless the target or half of it is about the same (120 Hz with 60 Hz reported).
  It can't be told apart then.
- **Tests:** `test_dynamic` in `test/display_sim.c`, `test_dynamic_rate` and
  `test_dynamic_evidence` in `test/d3d12_vrr.c`, WARP cases `d3d12-dynamic-refresh-*` with
  `--d3d12-test-display-dynamic`.
- **Open:** the reported rate is paced by the CPU clock. If the compositor shows the window
  for long, a difference between both clocks could repeat or drop a frame now and then. Not
  measured. The D3D11, Vulkan and OpenGL outputs were not looked at.

## Late mode: the GPU is too slow for the video (2026-12-23)

`video/out/late_frames.[ch]`, driven by `vo_driver.plan_frame` (`vo.c`
`plan_current_frame()`, `vo_gpu_next.c` `plan_frame()`), for VRR, fixed-rate fallback
and plain sync interval 1. Not with frame generation, which has its own governor.

- **What was wrong:** reported as back-and-forth judder at 100 % GPU load. The
  renderer prepared frames that the player then dropped unseen (1.4 to 2.2 renders
  per shown frame), and lateness only became known after the queue, so several frames
  were dropped in a row. The pictures were 12 to 85 ms away from the time they
  belonged to, in changing directions. With VRR off, interpolation added small steps
  in between. No tearing is needed for this to look broken.
- **Rule:** a picture has to belong to the time at which it becomes visible. The next
  draw waits until the GPU is done with the last one, is made for the refresh at
  which the GPU will be done with it (`skip` vsyncs before it), and is left out if
  that is after its time. Repeats are not drawn. No interpolation, no preparing.
- **Start:** 5 of the last 8 frames late *and* the GPU never idle. Late frames alone
  can also mean that the GPU got its work too late. 3 of 8 gave false alarms at 24
  fps, 72 % load, depth 2. A draw that is blocked for more than two vsyncs by a full
  queue counts as late even though the GPU is idle at that moment: the queue only had
  room because the GPU had just finished. This was found on a real GPU, not in the
  model. **End:** below 85 % of the frame time for 1 s, doubled after each relapse.
- **Skipped vsyncs are not missed vsyncs.** They travel separately:
  `vo.c` accumulates absorbed `plan_frame` skips alongside `base_vsync` (clearing
  them in `reset_vsync_timings()`, on pause/seek, and on redraws) and forwards them
  on `vo_frame.planned_skips` only when the frame is actually drawn, where
  `vo_gpu_next.c` passes them to `ra_swapchain_fns.skip_vsyncs()`. That moves the
  pacer or the display deadline, `vo_vsync_info.planned_vsyncs` reports them, and
  the vsync estimate divides by them. `reset_vsync_statistics()` clears
  `planned_skips`/`reported_skips`/`present_sync_rearming`, `vrr_reset_after_resize()`
  clears `vrr.scanout`, and `vo_gpu_next.c` resets `mp_late_frames` on
  `timing_discontinuity` or failed frame acquire/submit. With plain sync interval 1
  the present is held back until the refresh before its target has passed
  (`hold_present()`), as DXGI has no "not before" time.
- **Confirmed delays move the display deadline (`mp_dxgi_deadline_delay()`):** the
  deadline comes from the submission time, which does not change until the queue has
  run dry. Without this, A/V timing is off by up to the queue until then, and the
  delay is reported twice.
- **Overload must not revert VRR:** the auto mode verifies the panel rate against the
  declared one; `pace_present()` moves `engage_time` along with late presents.
- **No redraw between two frames:** during display-synced playback a redraw request
  waits for the next frame, unless nothing was drawn for 100 ms. It showed the last
  frame, possibly a dropped one, at the wrong time.
- **Model** (`test/late_frames.c`: player, queue, GPU, display), before and after, at
  depth 6; depth 2 ends up the same:

  | Case | Shown fps | Position error (ms) | Longest hold (ms) |
  | --- | --- | --- | --- |
  | VRR, 60 fps, 24 ms per frame | 23 to 39 | 25.8 to 4.4 | 52 to 29 |
  | VRR, 120 fps, 10 ms | 66 to 82 | 11.8 to 1.9 | 22 to 15 |
  | VRR, 120 fps, 16 ms | 37 to 56 | 16.1 to 1.7 | 35 to 21 |
  | VRR off, 60 fps, 24 ms | 22 to 39 | 45.3 to 5.1 | 76 to 28 |
  | VRR off, 60 fps, 40 ms | 12 to 24 | 68.9 to 4.9 | 125 to 49 |

- **Checked on an RTX 5070 at 144 Hz** with a small program (artificial load, plain
  sync interval 1, no mpv): once started, pictures appear within 0.3 ms of the
  planned refresh on average, off by a refresh or more 1 to 3 times in 2 s (12 times
  in an earlier run at 120 fps). Not checked on hardware: the VRR path, and playback
  in mpv.
- **Rejected:** a separate rule for VRR that renders ahead and picks the picture that
  fits best. The common rule needs less code and one render per shown frame.
- **Log:** `vo/gpu-next=v`: "GPU is too slow for this video", "Slow GPU: N frames
  shown, M dropped" every 2 s, "GPU is fast enough again". `--perfprofiling`:
  `late-frames`.

## Reading the stats overlay

- **`estimated-display-fps` "disappearing" is usually convergence, not a
  dropout (2026-08-29).** `append_fps()` in `player/lua/stats.lua` collapses
  the specified and estimated rates into one line when their OSD strings are
  equal (4 decimals, trailing zeros trimmed). Under managed VRR the pacer
  realizes the declared rate essentially exactly, so the estimate converges
  onto it - field log 16-28-37: declared 119.969167 Hz, estimated 120.4160 at
  1.4 s, 120.0017 at 8.9 s, then locked at 119.9692 from ~10 s on, which is
  the same OSD string as the declared rate. The line then read
  `Refresh Rate: 119.9692 Hz` with no label at all, which is indistinguishable
  from the property being unavailable. The collapsed line is now labelled
  `(specified = estimated)`.
- A genuine dropout looks different: the estimate is *unavailable*, so no
  refresh-rate line carries an estimated value and `vsync-jitter` disappears
  with it. That happened until 2026-08-29 through
  `update_vsync_timing_after_swap()`'s timing-discontinuity branch - see the
  managed-VRR section above.
- `est_interval_us` is column 26 of `frames.tsv` (`jitter_pct` is 27); the
  header line names every column, and mis-reading it as jitter makes a healthy
  jitter decay look like an estimator collapse.

## Model (verified 2026-08-03 against `video/out/d3d12/context.c` and
`video/out/dxgi_vsync.c`)

- Refresh-rate estimator (`video/out/dxgi_vsync.c`, shared with D3D11):
  - A new estimate is only seeded from a multi-refresh window (>= 4
    refreshes), never from a single-refresh delta, so one incoherent DXGI
    pair cannot lock the clock (this was the 240 Hz HDR "video too fast"
    root cause).
  - Steady-state samples are folded into a 7/8 EMA only within ±10 % of the
    running estimate; outliers are counted, not applied.
  - After 12 consecutive out-of-band samples the estimate is discarded and
    re-measured, so genuine rate changes (HDR/mode switches) and locked-in
    wrong values always recover.
  - Seeds landing on an integer multiple/fraction (2x, 1/2, ...) of the
    reported rate are rejected up to 3 times (typical DXGI counter
    aliasing), then trusted anyway. **That check is disabled under managed
    VRR** (`mp_dxgi_vsync_set_variable()`, 2026-08-29): there the whole-factor
    relation is the normal case, not an artifact - a panel following a
    declared 48 Hz grid on a 144 Hz panel measures exactly 1/3 of nominal,
    and driver LFC lands on the other multiples. Feeding the *declared* rate
    as the nominal (which is what `vo_get_display_fps()` returns while
    engaged) merely moved the problem: then the follow case looks fine and
    every LFC multiple is rejected instead. The nominal stays physical and
    the heuristic is switched off.
  - Timelines going backwards return -1 (caller resets vsync state); stale
    pairs (one field advanced, the other not) are neutral.
- Deadline prediction (2026-08-30): a fresh coherent
  `SyncQPCTime + queued * duration` remains the phase candidate, but DXGI can
  freeze `GetFrameStatistics` while `GetLastPresentCount` keeps advancing.
  Independently re-anchoring every present to that same stale timestamp
  produced a 2x/0x interval alternation and eventually a false ~30 Hz clock.
  `mp_dxgi_deadline_update()` keeps a local present serial, projects the
  candidate phase onto the nearest strictly monotonic slot, continues the
  grid when the candidate is missing, and advances only when the submission
  really missed whole slots. Unit tests pin stale, missing, reset, serial-gap,
  and genuine-submit-stall cases.
- Queue-depth fallback (updated 2026-08-30): `GetLastPresentCount` can be
  stuck, or the complete `GetFrameStatistics` tuple can be zero/frozen, on
  some driver/swapchain states. Both conditions use the configured frame
  latency (`swapchain-depth`) as a constant phase offset. The monotonic
  projector then prevents a frozen timestamp from creating alternating or
  backward deadlines; `dx_submit_count` and the raw frame-stat fields in
  perfprofiling expose the condition.
- Confirmed delays are already reflected in the queue depth
  (`PresentRefreshCount` lagging `SyncRefreshCount`), so no extra deadline
  absorption is needed.
- Late-submission advance: if the submission happened after the predicted
  refresh (`display_qpc < last_submit_qpc`), the deadline advances by the
  smallest whole number of refreshes instead of discarding the continuous
  DXGI timeline.
- Confirmed delay detector (`video/out/dxgi_present_sync.c`, shared with
  D3D11): a skipped vsync is only reported after the queue grows (more
  `GetLastPresentCount` submits than `PresentCount` displays) **and** a later
  sample shows a vblank gap between two actually displayed images
  (`PresentRefreshCount` delta > expected spacing). Intentional frame drops,
  startup/seek queue filling, and catch-up bursts are not reported; the
  detector arms only after 8 consecutive healthy samples.
- While the detector is still arming (startup, after resets), the contexts
  report `skipped_vsyncs = -1` so mpv's generic `vsync_skip_detection`
  covers that phase; once armed, confirmed gaps are reported and
  `skipped_vsyncs = 0` otherwise.
- Opt-in flag (2026-08-04): the contexts also set
  `vo_vsync_info.skipped_vsyncs_confirmed`. `video/out/present_sync.c`
  (wayland/drm/x11-present) sets `skipped_vsyncs = 0` to mean "statistics are
  valid", *not* "no skip happened", so keying the confirmed path off the
  value alone silently disabled `vsync_skip_detection` for those backends.
  Only the DXGI paths set the flag.
- `base_vsync` drift smoothing (`vsync_drift_smoothing()` in `video/out/vo.c`)
  keeps the core's wake phase aligned to the real presentation sequence even
  when the assumed `vsync_interval` differs slightly from the actual refresh
  rate (e.g. 143.964 vs 143.972 Hz measured on the dev rig). It runs for
  confirmed backends without counting delayed frames.
  **Regression to remember:** the smoothing needs `in->drop_point` to keep
  accumulating. The original version reset `drop_point = 0` after every swap
  in the confirmed branch, so `drop_point` never exceeded 1, the
  `drop_point > 10` guard inside `vsync_drift_smoothing()` never passed, and
  the whole correction was dead code - exactly the drift it was written to
  fix. `drop_point` is now only reset when a delay is actually counted.
- A DXGI-confirmed `skipped_vsyncs > 0` increments `in->delayed_count`
  directly. Previously it only re-enabled the jitter heuristic, which could
  decline to count the very delay DXGI had just confirmed, making the
  "0 vo-delayed" acceptance criterion weaker than it reads.
- **Removed divergence (2026-12-23):** `render_frame()` in `video/out/vo.c` woke
  up the core at `num_vsyncs < 3` (upstream: `< 1`), supposedly to queue the
  next frame early. It never did: `vo_is_ready_for_frame()` and the assertion in
  `vo_queue_frame()` require `< 1`, so the core only woke up, found the VO not
  ready and went back to sleep. The ahead-of-time prepare in `flip_page` gets
  its head start from the future frames of `vo_frame`, not from this. To really
  queue earlier, all three places have to change.
- **`swapchain-depth=6` latency tradeoff (shipped default, user decision):**
  depth only adds present-queue slack and costs a few extra back buffers in
  VRAM, but `max_frame_latency` is set from it, so DXGI may keep up to 6
  frames in flight - ~100 ms at 60 Hz, ~42 ms at 144 Hz - before a present is
  shown. That is invisible for straight playback (frames still land on their
  vsync slot) but it is real input-to-photon latency for seeks, OSD changes
  and pause/resume. It also scales the `GetLastPresentCount`-stuck fallback
  above, whose queue depth comes from the same option. Depth 2 must keep
  working (AGENTS.md constraint) and is what the prepare pipeline was built
  for; revisit the default if interactive responsiveness is ever reported.
- Disjoint/reset handling (updated 2026-12-25): `DXGI_ERROR_FRAME_STATISTICS_DISJOINT`,
  counter regression (`SyncRefreshCount`/`SyncQPCTime` moving backwards, `skipped < 0`,
  or `est < 0`), actual swapchain resizes (fixed-rate, synchronized fallback, and
  managed VRR — handled inside `resize()` so `control()`, `start_frame()` retry,
  and `reconfig()` stay uniform), `VOCTRL_RESUME`, `VOCTRL_REDRAW`, failed/skipped
  swaps, and freshly seeded fixed deadlines all reset stale statistics and surface
  `timing_discontinuity = true` (with `skipped_vsyncs = 0`, `confirmed = true`) so
  `vo.c` re-anchors without clearing `expecting_vsync` (avoiding mid-playback
  out-of-turn redraws) and without diffing wall-clock fallbacks against queued
  deadlines. On same-display VRR resizes, an already-confirmed panel lock is
  preserved instead of restarting the 3 s confirmation timer. Transient DXGI
  frame-statistics errors during managed VRR keep reporting the declared pacer
  grid instead of dropping a slot.
- **Unit conventions (`vo_frame` vs `vo_internal` / `mp_late_frames`, verified
  2026-12-25):** `vo_frame.vsync_interval`, `vsync_offset`, and
  `ideal_frame_duration` are in **seconds** (`player/video.c`), whereas
  `vo_internal.vsync_interval` and `mp_late_frames` use **nanoseconds**.
  `frame_slots.h` owns both conversions (`vo_frame_to_late_draw()` and
  `vo_frame_retime_display_grid()`, covered by `test/frame_slots.c` and
  `test/late_frames.c`) so neither site can drift back to raw-second vs ns
  comparisons. Output target size changes call `mp_late_frames_resized()` to
  clear stale resolution-dependent GPU cost samples and exit backoff.
- VO-side deadline: `get_display_synced_frame_end()` in `video/out/vo.c`
  returns `0` (no display-synced deadline) when a frame is already queued,
  so a frame that appears after the player-side readiness check cannot trip
  the `!in->frame_queued` assertion or hand out an invalid deadline.

## Invariants

- `sync_interval=1` sets no tearing flag; tearing/VRR only with explicit
  `--d3d12-sync-interval=0`.
- Single DIRECT queue for graphics/compute/transfers; no async queues.
- `get_vsync()` is pure feedback. Sleeps occur only before Present in the
  managed-VRR pacer and the refused-auto logical-grid pacer; neither polls.
- Fresh DXGI statistics supply the physical phase. Stale/missing statistics
  continue a monotonic present grid with a constant configured queue-depth
  offset, never an independently re-anchored wall-clock deadline.

## Decode pipelining and ahead preparation (d3d12va) — verified 2026-08-29

- The d3d12va mapper waits on each frame's decode fence before rendering:
  `mapper_map` in `video/out/d3d12/hwdec_d3d12va.c` passes
  `.wait = {frame->sync_ctx.fence, frame->sync_ctx.fence_value}` to
  `pl_d3d12_release_ex`, which issues `ID3D12CommandQueue_Wait` on the
  renderer's DIRECT queue.
- Field verification (2026-08-04, 8K60 AV1 at 144 Hz): in steady state the
  decode fence IS signaled at map time (`decode-behind` fired only once,
  right after a mid-run seek). The steady-state 13-20 ms `draw` per video
  frame is therefore NOT the decode fence. The `acq_us`/`osd_us`/`rnd_us`
  phase columns attributed it to `rnd` (`pl_render_image_mix`); the swapchain
  acquire is small (avg ~1.5 ms) and depth-invariant (2/3/4/6 all show the
  same 13-20 ms render blocks; depth only adds present-queue slack).
- HDR peak detection history (verified 2026-08-04 in the libplacebo fork):
  the original synchronous readback (`update_peak_buf(force=true)` ->
  `pl_buf_copy` + `pl_buf_read`, on D3D12 a blocking fence wait) serialized
  CPU against the previous frame's GPU work (13-19 ms at 8K EWA).
  `allow-delayed-peak-detect=yes` was tried and REVERTED (ac5d742a20) for
  quality (dropped unread histograms -> stale peak on transitions).
- Current design (updated 2026-12-25): `prepare_frames_ahead()` posts completed
  PRE entries first and starts at most one new PRE per flip. On cadences with
  at least ~2 refreshes per source frame (`vo_frame_split_prepare()`, covering
  24/30/50/60 fps on 48-240 Hz and every `m >= 2` managed-VRR grid), it runs at
  most **one** prepare phase (`POST` or `PRE`) per flip so neither flip submits
  a full source frame's PRE+POST work back-to-back (which overflowed a single
  slot and trapped `vrr_present_mode()` in `Present(1)` cooldowns at moderate
  GPU load). Near 1 refresh per source frame (e.g. 60@60, 120@120, 100@144),
  both phases still run per flip to sustain 1-frame-per-flip prepare throughput.
  At exactly 2 refreshes per frame the split leaves no spare flip, so (since 2026-12-30)
  both phases also run while more than 2 are pending (`vo_prepare_one_phase()`), and
  frames are dropped from the list once they were drawn. Before that a single lost flip
  left the preparation behind until the next seek. Test: `test/frame_slots.c`.
  PRE owns the source's
  only D3D12VA acquire, records the raw-plane peak histogram, renders the
  deband/chroma/color-decode composite, then releases the source. The keyed
  POST consumes that prepared texture without reacquiring the decoder surface;
  the histogram is already in flight and is consumed by POST's non-blocking
  poll, so tone mapping keeps the same-frame smoothed peak with zero delay.
  `PL_PREPARE_PEAK` remains supported, but mpv no longer schedules a separate
  PEAK pass because that duplicated the source acquire/fence wait.
- Pending preparation owns an `mp_image` reference and one mapped metadata
  snapshot until POST retirement. Completion is per entry (never blanket-set
  across the pending list), and resize/reconfig/ICC/options/reset/cache-flush
  transitions discard pending entries before pointers or render parameters can
  go stale. POST validates the source/target metadata, render-parameter hash,
  crop, PRE slot ownership and peak association; a mismatch or implicit crop
  falls back to FULL and reacquires the source rather than dereferencing a
  textureless zero-copy frame.
- The final frame-cache FBO pool is compatibility-keyed. It searches for a
  texture whose dimensions, depth, exact format and capability superset match
  `pl_tex_recreate`; incompatible size/format variants remain in a bounded
  eight-entry pool instead of being blindly popped and destroyed. This is the
  root fix for the field log's 676 repeated 3628x2041 RGBA16F allocations
  (~59 MiB each).
- Field verification (2026-08-29 profile `2026-08-29_02-30-41`):
  `flip:prepare` p95/max were 21.50/119.50 ms while `swap:present` p95 was
  0.50 ms and `flip:submit` p95 0.25 ms. The capture also had 1485 late
  decode maps across 572 frames. Interpretation: Present/VRR pacing was not
  the collapse; allocation churn and redundant source acquisitions amplified
  decoder-fence back-pressure on the shared DIRECT queue.
- REJECTED: the early pre-deband histogram (69daccc284, removed in
  601cf8af25). Its synchronous flush drained the whole depth-2 queue
  (12-18 ms/frame -> 8K60 collapse), and its full-res scratch churned
  265 MB/frame. The 601cf8af25 design (recording in POST, 1-frame lag) was
  superseded by the early raw-plane dispatch because the histogram must be
  submitted a full flip before the tone-map build to be executable in time.
  That dispatch now runs at the start of PRE while PRE owns the source acquire,
  achieving the same-frame peak without blocking or reacquiring the frame.
- `allow-delayed-peak-detect` now only controls whether the tone map shares
  a dispatch with the histogram (FBO indirection); the readback is always
  asynchronous in this build.
- **The PEAK phase shipped inert and nobody noticed (fixed 2026-08-04).** Two
  independent bugs, each of which failed silently:
  1. `pl_shader_detect_peak_tex` (removed again on 2026-12-23, see
     `hdr-tonemapping.md`) spelled the sampler in its GLSL as the
     literal `PeakTex`. `sh_desc()` *rewrites* `desc.name` into a
     shader-private identifier and returns it (`sh_fresh_name` in
     `src/shaders.c`), so the emitted shader referenced an undeclared symbol
     and never compiled. Every other `sh_desc` call site in libplacebo
     captures the returned `ident_t` and interpolates it with `"$"` - this
     was the only exception. **Rule: never spell a descriptor's requested
     name in GLSL; always use the ident `sh_desc()` hands back.**
  2. `pl_render_image_prepare` called `pass_init(&pass, false)`, so the
     source frame was never acquired. On the zero-copy hwdec path the plane
     textures only exist after `frame->acquire` runs, so
     `hdr_record_peak_next` found `plane->texture == NULL` and bailed. The
     PEAK phase now inits with `acquire = true` and reads `pass.image`.
  3. Uncovered by fixing (2): the PEAK path dispatched without calling
     `pass_begin_frame()`. That function is what points the renderer's
     dispatch info callback at the current `pass_state`
     (`pl_dispatch_callback(rr->dp, pass, info_callback)`), and `pass_uninit`
     does *not* clear it - so the pointer left over from the previous pass
     dangles and `pl_dispatch_compute` crashed in `info_callback`
     (ACCESS_VIOLATION, 31/34 acceptance cases). **Invariant: every dispatch
     on `rr->dp` must be preceded by `pass_begin_frame()` for the pass that
     owns it.** The PEAK pass also uses `PL_RENDER_STAGE_FRAME` so its
     dispatch does not overwrite the blend-stage perf stats of the actual
     present.
  The failure was invisible because the old code set
  `PL_RENDER_ERR_PEAK_DETECT` on failure - which *also* disables the fused
  fallback in `pass_scale_main` - so HDR silently fell back to static
  metadata. It no longer sets that flag; a failed early dispatch just leaves
  `rr->peak_sig` clear and POST records its own histogram.
- Pairing: `rr->peak_sig` plus the metadata/parameter `peak_key` identify the
  exact frame generation whose histogram an early phase recorded.
  `render_frame_cached(POST)` only sets `peak_early` when both match, and
  prepare failures, orphaned PRE slots, synthesis, cache flushes and invalid
  generations clear the association.
- The dispatch grid is `w/16 x h/16` (floor, not ceil). A partially covered
  work group would sample clamped coordinates and fold duplicated edge texels
  into the histogram, biasing both the percentile and the work-group average;
  dropping the <16 px border counts every remaining pixel exactly once.
  Planes smaller than one group stay on the fused path.
- Invariant: the peak readback never blocks the present path; a histogram is
  always consumed or dropped before the next one is recorded (no buffer
  leak); `pl_shader_detect_peak` must appear in the shader dump of the
  tone-map cases (WARP check) - if missing, peak detection is silently
  disabled (static metadata peak).
- Regression coverage: acceptance case `hdr-early-peak-detect` (hardware
  only) asserts the early kernel's GLSL positively (its
  `// hdr_record_peak_next` marker and plane sampling) and forbids both the dispatch-failure
  warnings and libplacebo's TRACE `"Peak detection buffer not yet ready,
  dropping"` - the latter fires for every histogram that reads back empty,
  so it catches a kernel that compiles but never runs.
- `vd-queue-enable=yes` with a bounded sample cap DID eliminate the decode
  fence waits, but it regressed the present stream (~10x more missed vsyncs
  in steady state) and was therefore NOT shipped. It remains available as an
  option for the seek-recovery case.
- Invariant (diagnostic): if a frame's decode fence is not completed at map
  time, perfprofiling records `decode-behind` (rate-limited to 1/s) and the
  render queue stalls. This is the signature of just-in-time decode after
  seeks/resets, not of steady-state playback.

## Submission and lifetime rules in the libplacebo backend (2026-12-23)

- **Observing or freeing something never submits.** `pl_timer_query` and
  `pl_d3d12_defer_release` used to call `pl_d3d12_cmd_submit()`, which split a
  frame into many command lists (every hwdec unmap frees views) and could close
  a list that a caller was still recording. A timer whose dispatch is still in
  the open list reads as "no result yet"; released objects are tied to the fence
  value that the open list will get.
- **Buffer readback is staged by the poll.** A host-readable DEFAULT-heap buffer
  needs a copy to a READBACK heap. `pl_buf_poll` records it and reports the
  buffer as busy until it is done, so the following `pl_buf_read` is a memcpy.
  Before that the poll only waited for the buffer itself, and the read then
  waited for a copy queued behind the whole current frame. Any GPU write or
  upload to the buffer invalidates the staged copy. So whoever keeps several buffers in
  flight has to poll each of them once when it is submitted, not only the oldest.
- **Completion callbacks run after the deferred releases.** Whatever a callback uses
  needs a reference of its own (`struct download_callback`).
- CPU-only descriptor heaps (needed for every wrapped plane of every frame) and
  retired upload pages are pooled; both pools are bounded.
- Descriptor tables are completed with null descriptors on resource binding
  tiers 1 and 2, where every descriptor in a table must be valid.
- A swapchain format or color space that DXGI rejected is remembered until the
  request, the size (format) or the output (color space) changes.
- Coverage: `polled_readback_test`, `no_implicit_submit_test`,
  `upload_page_recycle_test`, `mapped_buf_tex_download_test` and `delayed_peak_test` in
  libplacebo's `src/tests/d3d12.c`. mpv builds with `-Dlibplacebo:tests=false`. A separate
  build is not needed: compile `d3d12.c` and `gpu_tests.c` with the arguments of
  libplacebo's `renderer.c` and link them with the `LINK_ARGS` of
  `test/gpu-range-conversion.exe`, both from `build/build.ninja` (10 s for all on WARP).

## Startup prefill (verified 2026-08-03)

- On the initial restart of a file, `player/video.c` now waits for the full VO
  frame queue before presenting the first frame when display-sync is active
  and the VO requests more than 2 frames (e.g. interpolation). This moves
  shader compilation and interpolation queue warmup ahead of playback start.
- While the first frame is still held in `next_frames`, `player/audio.c`
  `get_sync_pts()` uses `next_frames[0]->pts` so audio can fill its buffer
  without waiting for `STATUS_READY`. The first frame is only presented once
  audio is ready (or `--video-start-prefill-wait` expires), which avoids the
  one-off A/V phase error that otherwise produced a mistimed frame right at
  startup.
- The wait bounds both parts, queue filling and audio, from the moment two
  frames are available (until 2026-12-23 it only bounded audio, so a slow
  decoder delayed the start until the whole queue was full).
- Controls: `--video-start-prefill=auto|yes|no` (compiled default `no`; the
  shipped `mpv.conf` sets `auto`) and `--video-start-prefill-wait=<seconds>`
  (compiled default 0; the shipped `mpv.conf` sets 0.25). Ordinary seeks,
  sparse/cover-art streams, untimed output, and `--video-latency-hacks` are
  unaffected.
- The first 250 ms after initial start is treated as A/V lock warmup: the
  one-off drop/repeat correction caused by audio device startup latency is
  not counted in `mistimed-frame-count`. Later mistimed frames count normally.
- **Invariant: the prefill exception in `get_sync_pts()` must stay gated on
  `startup_prefill_active` *inside* the `video_status < STATUS_READY` branch,
  never replace the branch.** Upstream returns `false` there ("wait until we
  know a video PTS"). Returning `true` with `*pts == MP_NOPTS_VALUE` makes
  `ao_process()` call `mp_aframe_clip_timestamps(af, MP_NOPTS_VALUE, ...)`,
  which trims nothing - see "Post-seek audio start" below.

## Post-seek audio start (verified 2026-08-05)

- The demuxer answers a seek by landing on the keyframe before the target, so
  its first audio packets can be a whole GOP early. mpv trims them to the
  video position: `get_sync_pts()` -> `ao_c->start_pts` ->
  `mp_aframe_clip_timestamps()` in `ao_process()`. `mpctx->video_pts` is
  `MP_NOPTS_VALUE` for the whole post-seek audio prefill, so the trim depends
  on `get_sync_pts()` reporting "PTS not known yet" and making audio wait.
- Failure mode when it does not (fixed 2026-08-05): audio prefills untrimmed
  from the keyframe and, since it becomes ready long before video has decoded
  the GOP up to the target, `audio_start_ao()` starts it there. Video starts
  at the target, so `last_av_difference` is minus the GOP distance.
  `handle_display_sync_frame()` answers with
  `drop_repeat = -av_diff / vsync`, clamped to `num_vsyncs * 10` - every
  frame is held 11-22 vsyncs, i.e. **the video plays at ~1/11 speed until
  audio catches up**, once per GOP-distance second. Measured on a 120 fps
  3840x2160 capture: GOP distances 0.86-1.91 s produced av_diff -0.73 to
  -1.81 s and the matching seconds of slow motion.
- The symptom looks random because its size is the distance from the seek
  target back to the keyframe: a seek landing right after a keyframe shows
  nothing, one landing late in a GOP stalls for seconds.
- Signature in a perfprofiling session: a `seek reset` event followed by a run
  of `mistimed` events with large negative `av_diff` and
  `drop_repeat` 10/20, av_diff decaying at ~1 s per second of wall clock, and
  `pts_s` in `frames.tsv` (which is the *scheduled display time*, not the
  source PTS) advancing by `num_vsyncs * vsync` per frame.
- Covered by the `post-seek-avsync` acceptance case (hardware only, needs a
  fixture with audio): for each exact seek it checks that audio starts within
  0.25 s of the target and that `avsync` stays inside 0.25 s, and it fails if
  no seek target landed at least 0.30 s after its keyframe, so a
  short-GOP fixture cannot make it pass vacuously.

## Diagnostics / failure modes

- Acceptance counters: `output drops`, `vo-delayed`, `mistimed` must be
  0/0/0 after warmup with audio and the stats overlay active; GPU P95 must
  stay below 80 % of the frame budget.
- A `D3D12 present feedback: confirmed N skipped vsync(s)` (or D3D11 variant)
  verbose log line marks a real detected presentation delay.
- On estimate (re)seed, `D3D12 display sync: measured X Hz (reported Y Hz)`
  is logged; if the measured rate diverges > 5 % from the reported one it is
  a warning (trusting the measured rate).
- Repeated estimator re-measurements (>= 3 within 3 s) log a warning that the
  vsync clock is unstable - this is the variable-refresh-rate signature
  (G-Sync/FreeSync forced by a driver profile even without `ALLOW_TEARING`).
  Fixed-rate display sync is unreliable in VRR; disable VRR for the
  application or use `--d3d12-sync-interval=0`.
- The stats overlay logs `D3D12 sync: nominal X Hz, estimated Y Hz, jitter Z`
  once per second and shows the same line in the OSD, plus the peak GPU pass
  time (budget check: ~4.17 ms at 240 Hz). `estimated-display-fps` is the
  achieved presentation rate of the (real) sample stream; under GPU
  overload/occlusion it can be a few percent below the display rate.
- Every mistimed frame logs `mistimed frame: av_diff ... vsync ... num_vsyncs
  ... drop_repeat ...` (`player/video.c`, verbose), so field logs can tell
  A/V-drift corrections apart from render/decode stalls.
- Trace with `--msg-level=vo/gpu-next/d3d12=trace` (or `all=debug` plus
  `--log-file=...`); acceptance runs keep per-case logs under
  `build/d3d12-acceptance-logs/`.
- On device removal/hang, look for `DXGI_ERROR_DEVICE_*` first and use
  DRED/WARP or a dump instead of guessing from the HRESULT alone.
- Frequent `DXGI_ERROR_FRAME_STATISTICS_DISJOINT` resets point at an
  unstable display path (mode changes, HDR switches).
- A `video start prefill: not ready after ... ms` log line means the startup
  gate fell back to the old fast-start behavior because audio/VO readiness
  took longer than `--video-start-prefill-wait`.
- With `--msg-level=cplayer=v`, a successful gate logs
  `video start prefill: first frame presented` immediately before
  `first video frame after restart shown`.

## Open questions / stale-risk

- The 2026-08-02 running log claimed display-resample A/V drift tuning with
  a 250 ms lowpass and 1 s recovery. Corrected 2026-08-04: those constants
  *are* present, but in `player/video.c`
  (`adjust_audio_drift_compensation`: `AVD_FILTER_TIME = 0.25`,
  `AVD_RECOVERY_TIME = 1.0`, both 10x more aggressive than upstream's
  1.0/10.0) - not in `video/out/vo.c`, which is where the earlier note
  looked. `video/out/vo.c` keeps upstream's `desync / 10` base-vsync
  smoothing. The audio-drift constants are a deliberate, unmeasured tuning
  choice the user has decided to keep; if audio artefacts are ever reported
  on display-resample, revert them to 1.0/10.0 first.
- Last recorded hardware quality result (2026-08-02, `d3d12-info65.json`)
  was 0/0/0 in a 65 s run; re-verify with the current gate before claiming
  the acceptance rule is met.
- Paused refresh (2026-10-29) is unverified on hardware: whether the user's
  G-SYNC Compatible panel reports its maximum rate while paused, how the
  depth-6 queue feels for paused OSD/frame stepping, and whether resume after
  a long pause stays drop-free. The two acceptance cases were added but not
  run.

## Last verified

2026-10-29 (paused refresh): full `build-release.py` build (fresh Meson
setup) succeeded with no warnings in the touched files; `meson test
d3d12-vrr` passed (including `test_pause_refresh_gate()`); `--list-options`
reports `--d3d12-vrr-pause-refresh` default `auto`, matching the acceptance
manifest. No mpv playback or acceptance runs.

2026-10-29: pause/resume request handling rechecked against
`video/out/vo_gpu_next.c:control()`, `video/out/d3d12/context.c`
(`update_vrr_state()`, `vrr_disengage_at()`, `vrr_switch_present_mode()`),
`video/out/d3d12/vrr.c:mp_d3d12_vrr_target()`, and
`subprojects/libplacebo/src/d3d12/swapchain.c:sw_swap_buffers()`.
`test/d3d12_vrr.c:test_pause_gate()` and
`TOOLS/lua/d3d12-vrr-pause.lua` cover managed state only. No mpv playback,
acceptance or unit tests were run. The direct NVAPI probe above verified
shared API state and restoration only. The hardware results
below are historical, not new verification of physical pause-time VRR release.

2026-08-30 against `video/out/d3d12/context.c` (`get_vsync()`, VRR and fixed
fallback pacing),
`video/out/d3d12/vrr.c`, `video/out/dxgi_vsync.c`,
`video/out/dxgi_present_sync.c`, and `video/out/vo.c`
(`update_vsync_timing_after_swap()`, `get_display_synced_frame_end()`).
Hardware reproduction used the supplied 3840x1600 25 fps HDR Good Omens file
on the 240.016 Hz PG32UCDP. The display refused the declared 99.317 Hz auto
attempt, then the synchronized fallback held 120.008 presents/s (measured
120.05 over steady state), `estimated-display-fps` stayed 120.011 Hz, media
PTS advanced at 1.000x wall time, and jitter stayed effectively zero. With
depth 2 the queued-display lead stayed around 8 ms; with the installed depth
6 it stayed 22-33 ms. After the transition, output-drop, delayed and mistimed
counters did not increase; there were no ring drops, confirmed present delays,
or late D3D12VA maps. Pause/resume and the full seek/window/minimize/focus/
fullscreen/swapchain-recreation lifecycle passed on the same file. The two
startup/transition output drops (and one depth-6 transition mistimed sample)
are cumulative warm-up events caused while the interpolation pipeline is
compiled; steady-state acceptance baselines counters after the fallback.
All 271 Meson tests pass (the Fontconfig pytest case needs the repo-local
`pytest-tap` path), including `d3d12-vrr`, `dxgi-vsync`, and the 92-240 Hz
PG32UCDP EDID fixture.
