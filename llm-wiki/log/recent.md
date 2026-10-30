# Recent log

Newest first. Archive old entries when this file grows too long.

## 2026-10-30 - automatic D3D12 GPU deinterlacing audit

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
The week's series (managed VRR b35a0ab460..671ffb882d, ahead-prepare stall
fix 8f2bdc5374 + libplacebo 813b1ac26c, FG backends 5ced8523b0, EDID floor
cb284b7bbe) held up; two defects found and fixed, several suspicions
investigated and cleared.

- **Fixed: `vrr_multiple()` integer-cast overflow** (`8571497bd9`).
  `ceil(want / video_rate)` was cast to int unbounded; an absurd
  `--d3d12-vrr-min-rate` overflowed it (UB; on x86 a wrapped negative that
  silently engaged VRR at the bare video rate). `want` is now clamped to the
  cap before the cast and the largest fitting multiple is derived in O(1);
  the decrement loop stays as the float-rounding guard. Unit test
  `test_min_rate_overflow` (would fail pre-fix with 24 instead of 120 Hz).
- **Documented, not changed: the EDID range-limits offset-flag asymmetry**
  (`fb6eda4dce`). The min +255 flag is applied only when the max flag is set.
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
  in both directions); the player A/V phase rebase (671ffb882d) - the
  rebased offset cancels only the presentation-epoch step; content stagger
  lives in the pts values themselves, is invisible to av_diff at
  pts-matching, and is therefore not masked; the rebase is armed and
  consumed on the main thread only (no race); `update_display_fps` retimes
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
  `f2c1fd5f4-dirty`) `est_interval_us` is only unknown for the first 12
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

Review of the four managed-VRR commits (`b35a0ab460`..`8f2bdc5374`) plus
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

## 2026-08-25 — Low-level DirectML release candidate validated locally

- The clean local Windows release gate completed with the low-level DirectML
  backend compiled into the static D3D12 build: feature parity passed, WARP
  acceptance passed 50/50 executed cases (5 hardware-only skips, 0 failures),
  and `build-release.py` produced the distributable ZIP.
- A focused native-D3D12 run of the release binary selected
  `DirectML FP32, zero-copy, one D3D12 DIRECT queue`. The RIFE 4.25 fixture
  passed both validators: tensor max `|diff| = 4.172e-07` and complete texture
  bridge max `|diff| = 1.783e-04`, both below the `1e-3` gate.
- The release build initially exposed a VS 18 environment edge case: vcvars
  emitted lowercase `path` while the inherited user environment retained
  uppercase `PATH`, and an inherited Git `usr\\bin` entry shadowed MSVC's
  `link.exe`. Release/dev-shell entry points now merge PATH keys
  case-insensitively, remove the inherited Git entry, append one safe copy, and
  fail fast if linker shadowing returns. No system PATH was modified.
- `auto` deliberately remains the shader backend because measured DirectML
  acceleration is about 1.82x at 1080p and therefore does not clear the 2x
  promotion gate; users must select `--frame-gen-backend=directml` explicitly.

## 2026-08-25 — D3D12 frame-generation backend evaluation on RTX 5090

- Added explicit `shader|directml|ort-dml|ffx|nvidia-fp4` backend selection. `auto`
  remains the fp32 shader reference; FFX and NVIDIA choices fail clearly in the normal
  build rather than silently falling back.
- Implemented a same-device/same-DIRECT-queue low-level DirectML fp32 hybrid plus input
  and `run_head()` source-signature caches. It is numerically correct but only ~1.82x
  faster than shader at 1080p median (17.15 vs 31.20 ms), below the required 2x gate.
- Implemented fixed-shape ORT-DML research integration with caller-owned D3D12 buffers,
  the renderer's DIRECT queue, CPU fallback disabled, and a process-local unpacked
  runtime. Standalone 1080p median is 9.85 ms, but 4K p95 is 100.71 ms; integrated
  D3D12VA playback misses both tested 4K60-to-120 and effective 1080p60-to-120 targets.
- Experimental DXIL did not improve the 1080p median. The official FidelityFX FI probe
  reaches 1.61 ms p95 at 4K, but neutral depth/zero motion vectors make its fixture output
  virtually identical to linear blend and far outside the RIFE quality gate.
- RTX D3D12 Video ME supports 16x16 quarter-pel, but FFmpeg uses separate VIDEO_ENCODE
  and COPY queues plus CPU readback, so it violates the project invariants.
- Blackwell NVFP4 remains unmeasured: CUDA Toolkit, TensorRT-RTX, and ModelOpt are absent,
  and official SDK access requires NVIDIA Developer login. No browser/login, install, or
  system configuration change was made.
- The official RIFE 4.26 archive was downloaded without login and evaluated. Its
  inference graph is identical to 4.25 (158 tensors, 5,664,776 parameters, 152
  dispatches), all three GPU phase fixtures passed, and an adjacent DirectML run showed
  no speed advantage. A simple translation fixture improved, but no real-scene corpus
  overturns upstream's current 4.25 recommendation; 4.26 is not promoted.
- Gates: incremental build green; full hardware acceptance 55/55. Meson 268/269, with
  only the unrelated Fontconfig pytest `--tap` environment error; fg unit tests passed.

## 2026-08-23 — GPU attribution corrected (5070, not 5090); user fullscreen session analyzed

- `nvidia-smi`: dev machine GPU is **RTX 5070**. Earlier "RTX 5090" labels in
  HANDOFF §5 / wiki were wrong; corrected in place. All recorded fg numbers are
  target-card (5070) numbers.
- User fullscreen session (`Programme/mpv/perfprofiling/2026-08-23_05-06-02`,
  BBB 1080p60 → 1440p144, binary hash == current tree): governor settled
  **div-4 / k=2** for all 3709 classified vsyncs; fg_gpu avg 6.80 ms p95 7.0
  (stddev 0.13 — inference itself rock-stable). Synth-frame draw total ≈13.5 ms
  vs 13.88 ms slot ⇒ ~97 % slot utilization → 94 vo-delayed / 18 drops /
  11 mistimed over 26 s. Repeated frames cost only ~0.5–0.75 ms (cached
  composite reuse works).
- Reading: div-4/k-2 is the cheapest learned mode available and sits exactly at
  its budget edge (allowance = 0.5·2·6.94 = 6.94 ms vs p95 7.0) — flapping risk.
  Remaining load levers for the user: `frame-gen-flow-scale=0.5/0.75`,
  `frame-gen-budget=0.65`, scaler A/B (EWA+deband ≈ 6.7 ms of each synth frame).
  Remaining runtime optimizations: split-K for starved coarse layers, fp16/DXIL
  storage path, LinAlg when retail — but the decisive fix stays a distilled
  student model (~5–10× less inference work).

## 2026-08-23 — fg convolution kernel vectorized; stats overlay integration

- `video/out/fg/conv.c`: staged im2col patch now vec4-packed (128-bit shared loads,
  vector accumulators); `pick_tile` replaced by a deterministic per-layer search
  (thread-decomposition invariant, shmem limit, bn<=cout waste cap, intensity,
  workgroup floor, coverage). Profiler labels carry the tile shape.
- Interleaved A/B (GPU later confirmed as RTX 5070, see frame-generation.md): 4K scale-0.5 div-1 ~6-10% faster end-to-end
  (104.9 -> 94.6 ms best-of-5), div-4 ~7%, 512² noise-level. Conv-side win is larger;
  the `16->4` full-res convt halved across the effort (28.9 -> 13.9 ms).
- Trap recorded: tiles violating `MT*NT == CONV_THREADS` silently corrupt output
  (self-test missed it - NT=1 tiers make stray threads store-guarded); fxc X3511 on
  dynamic local-vector indexing. Both guarded/documented in conv.c.
- Gates: fixtures regenerated v2 at div 1/2/4 (max |diff| ~5e-5 vs 1e-3 tol),
  `meson test` 266/266, WARP matrix passed, **full hardware acceptance passed 55/55**
  with `testvideo/8k60fpshdr.mp4` incl. native-D3D12VA `frame-gen-rife`.
- Housekeeping: root `fx512*.bin` fixtures and TOOLS/fg bytecode untracked + ignored
  (were accidentally committed); regenerate fixtures via `TOOLS/fg-reference.py`.
- New local test asset: `testvideo/bbb_sunflower_1080p_60fps_normal.mp4` — SDR 1080p60
  H.264, D3D12VA-decodes to NV12; light baseline for frame-gen testing where the 8K AV1
  gate clip is already saturated.
- User-config smoke on BBB 1080p60 @144 Hz (full EWA/deband chain): div-1
  overloads (172 drops, governor degrades), div-2 intermediate (60), div-4 clean
  (31 drops, ~692 synthesized of 1390 vsyncs). Confirms flow-div tiers as the
  practical quality ladder on this content class; visual ranking still open.
- FG status is now readable: `VOCTRL_GET_FRAME_GEN_STATUS` + properties
  `frame-gen-tier/repeat/gpu-us/synthesized/repeated` (unavailable while FG
  off / before first image), and stats.lua page 1 appends an `FG tier:` line
  next to Mistimed/Delayed when available. Snapshot lives in vo_gpu_next
  (`fg_st`, VO-thread-written, mutex-guarded) — commit `b4548d0ff4`.
- Unrelated pre-existing local edits in `video/out/d3d12/context.c` and
  `hwdec_d3d12va.c` observed and deliberately left uncommitted.

## 2026-08-10 — Remote branch cleanup: `private/*` deleted

- Deleted `Oblivionevil/mpvd3d12va:private/main` (`00fcc51c11`, leftover of the
  pre-rename `main`, fully contained in `d3d12`) and
  `Oblivionevil/mpvd3d12va:private/libplacebo-d3d12` (`a838094d67`, dev branch
  based on the deleted residue branch; its whole history is contained in
  `Oblivionevil/libplacebo:d3d12` = `6c3eb42518`, 0 unique commits).
- Verified before deletion: no open PRs, no branch protection, no references in
  scripts/workflows/docs on either repo.
- Local safety net: tags `backup/private-main-20260810` and
  `backup/private-libplacebo-d3d12-20260810` created before deletion (tips
  match the deleted refs). Also pruned the stale local tracking ref
  `subprojects/libplacebo:origin/libplacebo-d3d12` (`c01da9e5c3`, residue of
  the 2026-08-04 cleanup, ancestor of libplacebo `d3d12`).
- Remotes now carry exactly `d3d12` + `master` (both repos); `llm-wiki/overview.md`
  branches table updated accordingly.

## 2026-08-09 — learned RIFE frame generation is live and fully gated

- `--frame-gen=rife` now runs the complete external RIFE 4.25 graph through
  libplacebo compute, at `--frame-gen-flow-div=1|2|4`, then performs the final
  flow warp and mask merge at full source resolution with hardware bilinear
  texture sampling. Playback never downloads weights; missing, malformed, or
  incompatible models fall back safely to the ordinary render path.
- PRE-stage inputs are normalized full-range RGB in the source transfer with
  premultiplied alpha. The implementation keeps the renderer's normal queue,
  color-management, scaling, tone-mapping, overlay, and D3D12VA zero-copy
  contracts. Shared bounds-checked v2 fixture loading now drives both the
  buffer graph and texture-bridge validators.
- The automatic governor uses whole-frame non-blocking GPU timing, an EMA, and
  source-boundary-only changes. Its ladder is div 1 -> div 2 -> div 4 -> safe
  disable, with periodic probes and hysteretic recovery; display-grid repeats
  remain cadence-exact. Live option/tier changes update a synthesis signature,
  preventing libplacebo from reusing an image generated under stale settings.
- libplacebo commit `6c3eb42518` adds the source ratio/repeat contract,
  synthesis DONE/PASSTHROUGH/FAILED reporting, caller-visible info, and the
  signature-keyed cache contract. Endpoint color representation/color space
  must match before the callback runs, and the cache key is finalized after
  the callback so a governor transition labels the produced image correctly.
- mpv source commit `c38d5f6fd3` adds the learned path, governor, timing,
  lifecycle/config invalidation, profiling fields/outcome counters, native
  acceptance cases, unit tests, and user/developer documentation. Reduced-flow
  validation plumbing landed immediately before it in `c38b377dba`.
- Real-model numerical validation passed for buffer and texture paths at div
  1/2/4; the largest observed texture max difference was about `5e-5` at a
  `1e-3` tolerance. Standalone libplacebo built and tested with 11 pass, one
  environment skip (`opengl_surfaceless`), and zero failures.
- Full native-D3D12VA extended acceptance passed **55/55**, zero skipped, with
  the static zero-copy audit clean and benchmarks explicitly disabled. The
  documented `testvideo/8k60fpshdr.mp4` was absent, so the otherwise identical
  gate used `X:\2026-06-06 00-59-32.mkv`: AV1 3840x2160 120 fps, 10-bit
  BT.2020/PQ HDR, audio, 194.241 s. `meson test -C build -t 2` passed
  **257/257**. No manual/timed benchmark was run.
- Still open: human visual comparison of div 1/2/4, a non-blocking scene-cut
  detector (`fg_cut` remains reserved/zero), and an accelerated matrix backend
  if measurements justify one.

## 2026-08-06 — frame generation: ratio cap, and a Meson "hang" that was not one

- **The documented Meson regeneration hang does not exist.** See the corrected
  2026-08-05 entry below. It was an incomplete toolchain PATH; with the full
  environment `meson --internal regenerate` completes and a 508-target rebuild
  follows. New source files can be added normally.
- `--frame-gen-max-ratio` (default 3) caps the synthesis ratio by holding one
  image for `k` whole vsyncs.
  **First implementation was wrong and the measurement caught it**: quantizing
  the phase per source frame resets the grid at every frame boundary, so the
  synthesized image landed at an irregular offset - non-uniform cadence, i.e.
  precisely the judder the display-locked model exists to remove. Measured
  28 synth/s where the design predicted a clean fraction. Grouping now happens
  in *display* time via a vsync counter mpv supplies
  (`pl_frame_synth.vsync_index`), and the cadence is exact: 144 / 72 / 48
  unique images per second for k = 1 / 2 / 3.
- The cap is a real cost knob, not just a smoothness knob: vsyncs inside a
  group reuse the same image, so scaling and tone mapping are paid once per
  group. Measured at effective 4K60: `rnd` 288 us baseline, 799 us uncapped,
  442 us at `max-ratio=2`.
- `gl_FragCoord` orientation question from the previous entry is **resolved,
  no longer outstanding**: `dispatch.c` defines
  `frag_pos(id) = vec2(id) + 0.5` and
  `gl_FragCoord = vec4(frag_pos(gl_GlobalInvocationID), 0, 1)`, so
  `ivec2(gl_FragCoord.xy)` is the destination texel index, identity mapping,
  in both the compute and fragment paths.
- Acceptance: 3 WARP cases + 1 hardware-only case (`frame_gen_cases()`), with
  `check_frame_gen_active` failing on silent passthrough.
  `frame-gen-prepare-zero-copy` gets its own light fixture
  (`ensure_hwdec_sample()`: 640x360 @ 120 fps encoded by the mpv under test,
  streamed via stdin) because the harness's y4m is software-decoded and never
  touches the zero-copy path, while the gate samples drop frames so the
  prepare pipeline never stays populated.
  **Residual gap, measured across three fixtures and left honest:** the
  unmapped-plane state is not asserted. It fires twice in 12 s on 4K120
  content and zero times on either the 8K sample or the light fixture, so a
  `required` pattern would be flaky - and a flaky assertion ends up disabled,
  covering nothing. The guard stands on the crash repro plus the invariant
  (a zero-copy frame has no plane textures before `acquire`).
- Side effect of fixing the build environment: `meson test` is now 264/264.
  The two libxml2 shell tests that failed with exit 127 were missing a `sh`,
  which Git's `usr\bin` provides once it is on PATH.

## 2026-08-06 — frame generation phase 1: synthesis plumbing works end to end

`--frame-gen=blend` synthesizes on the display grid and presents through the
ordinary render path. No network yet - the only synthesizer is a linear blend,
which creates no new motion. Details and measured costs in
`frame-generation.md`.

- libplacebo: `pl_frame_synth` hook in `pl_render_params`, honoured by
  `pl_render_image_mix` (`mix_synth()`); the pre-stage composite texture became
  a pool so both bracketing frames can be alive at once.
- mpv: `--frame-gen=no|blend`, `--frame-gen-threshold`, per-vsync phase wiring,
  a rate-limited activity report with non-blocking GPU timing.
- **Bug found the hard way**: the per-vsync timestep was gated on
  `--interpolation`. With it off, `pl_queue` reports every frame at timestamp 0,
  every phase is 0, and synthesis degenerates to permanent passthrough - which
  looks exactly like working playback. That is why the activity report exists:
  "0 synthesized" is now visible instead of silent.
- **Latent NULL deref uncovered and fixed** (was a real crash, ~1.4 s into
  playback): see `frame-generation.md` "Implementation notes".
- Validated: WARP extended acceptance 49/49 before and after, mpv unit tests
  12/12, 4K hardware smoke runs clean (exit 0, 1147 frames synthesized in 10 s).
- **Not yet verified**: that the synthesized image is pixel-correct. The blend
  shader indexes with `gl_FragCoord`, which libplacebo uses the same way
  elsewhere, but nothing asserts orientation or content yet. A pixel-level
  acceptance case is the next thing owed.

## 2026-08-06 — ML frame generation design (no code yet)

Design written to `frame-generation.md` on user request. Nothing implemented; the
page is a plan, not derived knowledge about shipped behavior.

Findings that shaped it, verified against the tree the same day:

- The D3D12 backend compiles `cs_5_1` **DXBC** via `D3DCompile`
  (`d3d12/gpu_pass.c:24-26`, `d3d12/gpu.c:595-615`). No fp16, no wave ops, no DP4a,
  no matrix path. Any ML work must bypass libplacebo's shader compiler entirely.
- API research: **cooperative vectors are deprecated** - retail SM6.9 (Agility 1.619,
  2026-02-26) shipped Long Vectors and mandatory 16-bit/wave ops but not the matrix
  intrinsics; those moved to LinAlg Matrix in SM6.10, still preview. **DirectML is in
  maintenance mode** (deprecated at Build 2025). Conclusion: build on plain DXIL SM6.6
  compiled at build time and embedded, keep tensor backends behind an interface.
- `dxc.exe` 1.8.2502.11 + `dxil.dll` are already in the Windows SDK
  (`10.0.26100.0\x64\`), so build-time DXIL needs no new toolchain.
- **`rr->pre_tex` is a single shared texture by design** (`renderer.c:4109` and its
  comment). Frame generation needs two live at once, so pooling it is a required
  libplacebo change - this is the main structural risk in the plan.
- PRE output is source-res, plane-merged, debanded, chroma-upscaled, and still in the
  source `repr`/transfer; POST does scale + color convert + tone map + `draw_overlays`.
  That makes PRE the correct insertion point: identical provenance for real and
  synthetic frames, HDR arrives PQ/HLG-encoded (bounded, perceptual, no special case),
  and `--blend-subtitles=video` overlays stay out of the interpolator.
- `frame->ideal_frame_vsync` (`vo.c:1031` -> `vo_gpu_next.c:1843`) already is the
  per-vsync source timestamp, i.e. the interpolation timestep comes for free.

## 2026-08-05 — the "Display: 0 / 80 cd/m²" stats line

User question: the stats overlay permanently showed `Display: 0 / 80 cd/m²` on
the SDR test display. Not wrong, but it never meant anything.

- 80 = `DISPLAYCONFIG_SDR_WHITE_LEVEL`, which returns the fixed nominal 1000
  units (80 nits) whenever the display is not in an advanced color mode. mpv
  took it as the system reference white and put it in the target color space,
  replacing libplacebo's 203. Verified luminance-neutral by rendering a PQ
  ramp both ways (below the deband/dither noise floor), because the same value
  scales the tone curve output peak and the encode.
- Fix: report the level only in an advanced color mode
  (`mp_dxgi_sdr_white_level_from_hwnd()`), where it is the real "SDR content
  brightness" setting. The stats line then follows upstream's intent - it is
  hidden while everything is default and shows what actually deviates.
- Left alone: the black point still keeps the line visible (0 with an ICC
  profile, 0.088 from EDID without). That is genuine renderer input, and with
  a profile attached `--target-contrast` cannot override it without a
  libplacebo change (`pl_icc_params` has no contrast field).

## 2026-08-05 — HDR output was never reachable with the shipped defaults

Review of the HDR paths (HDR video on an HDR display, SDR video on an HDR
desktop) found the whole native HDR10 output path complete but unreachable,
plus three smaller issues. All fixed; details in `display-color.md`.

- **Root cause**: `hint = p->icc_profile->csp` in `vo_gpu_next.c` replaced the
  colorspace hint wholesale, and `icc-profile-auto` is a shipped default while
  Windows practically always returns *some* display profile. The SDR profile
  therefore overwrote the PQ hint before it reached the swapchain, so
  `SetColorSpace1()` never left `RGB_FULL_G22_NONE_P709`. Reproduced on the SDR
  test display by forcing the hint: `--target-trc=pq` alone kept color space 0,
  `--target-trc=pq --icc-profile-auto=no` reached color space 12.
- Forcing the swapchain (`--d3d12-output-csp=pq`) was worse, not better: the
  profile stayed attached to the target, so `pl_icc_encode` encoded the frame
  through the SDR tone curve into a PQ-tagged buffer.
- Fixes: the profile is dropped for an HDR target (`update_output_state()`),
  never replaces an HDR hint, and Windows' own color management (WCG/ACM) is
  detected per display so the profile is not applied twice.
- New behavior for SDR video on an HDR desktop: `--sdr-in-hdr-transfer`
  (auto/gamma2.2/srgb/keep, default auto). There is no passthrough on a PQ
  target, so a curve must be chosen; auto picks 2.2 unless the display profile
  programs a hardware LUT (MHC2), in which case it matches Windows' sRGB
  encode so that LUT's correction lands exactly once.
- Also: the D3D12 swapchain called `SetColorSpace1`/`SetHDRMetaData` on every
  presented frame (mpv sends the hint per frame); it now early-outs like the
  D3D11 backend.
- Coverage: 7 new acceptance cases (`hdr_output_cases()`), including a
  synthetic MHC2 fixture. The old `hdr10-output` case could not have caught
  any of this - it forced the color space and only grepped the swapchain line.

## 2026-08-05 — CI: shutdown-time render underruns are a harness false positive (fixed)

- CI run `v0.41.0-d3d12-ci.20260805-1` failed only `interpolation-oversample`,
  on BOTH attempts (retry fired): "render queue underrun" at t=19.6-19.8,
  while EOF had already been reached at t=10.85/19.0 and the case then exited
  normally at 19.8. Root cause: `check_no_startup_underrun` scanned the whole
  log for underruns after the "starting video playback" marker, so post-EOF
  teardown underruns (the drained render queue emptying while the VO shuts
  down) were counted as playback failures - a flaky false positive on slow
  2-vCPU WARP runners, not a renderer regression.
- Fix (`TOOLS/d3d12-acceptance.py`): the check now only counts underruns
  between "starting video playback" and the first EOF marker
  (`EOF reached` / `EOF code` / `Exiting... (End of file)`). Verified with
  unit-style log fixtures (mid-playback underrun still fails, post-EOF
  passes, no-EOF underrun fails) and a full local WARP matrix at HEAD:
  37 PASS + 3 by-design WARP skips (hdr-early-peak-detect,
  hdr-peak-reset-stability, post-seek-avsync - native-hwdec-only cases).

## 2026-08-05 — ICC targets no longer defeat the SDR gamma policy

With `icc-profile-auto` (shipped default) on a display calibrated to the
piecewise sRGB curve, bt.1886-tagged video came out visibly darker than the
same clip without a profile. Not a calibration or tagging problem: an ICC
target simply bypassed `--sdr-adjust-gamma`.

- Mechanism: libplacebo's `pass_fix_frames` forces
  `target->color.transfer = icc->csp.transfer` and `pass_output_target`
  encodes from linear light through `pl_icc_encode`, so mpv's as-is trick
  (pin the *target* transfer to the source's) has no effect once a profile
  is attached. The source was still linearized as bt.1886 and reproduced
  exactly, i.e. a real 2.4 -> 2.2 conversion against the panel.
- Fix: `icc_sdr_transfer()` in `vo_gpu_next.c` reinterprets the *source*
  transfer as the profile's detected TRC instead, which makes the ICC encode
  round-trip the tone curve. Details, guards and measurements in
  `display-color.md`.
- No new option: the wanted behavior is exactly `--sdr-adjust-gamma` applied
  consistently, ICC or not, and its default (`auto` = "no") already means
  render as-is. `--sdr-adjust-gamma=yes` restores the old conversion.
- Both sides of the mapping are whitelisted. The first cut allowed any
  non-HDR profile TRC, which would have passed bt.1886 content straight
  through to a 2.6 DCI or 1.8 calibration (or, absurdly, a linear one) -
  exactly the displays where the colorimetric conversion is the right
  answer. Narrowed to srgb/gamma2.2/gamma2.4/bt.1886 on the profile side.
- Coverage: `icc-sdr-gamma-passthrough`, `icc-sdr-gamma-adjust`,
  `icc-hdr-source-untouched`, `icc-exotic-gamma-untouched` in
  `TOOLS/d3d12-acceptance.py`, on 518-byte synthetic gamma 2.2 and 2.6 ICC
  profiles generated by `write_icc_gamma()` (no calibrated display or lcms
  tooling needed on a runner). The cases tag the source with
  `--vf=format=...` because the WARP fixture is SDR and the hardware one is
  HDR.
- Gotcha: `meson test` runs libxml2's two shell tests through Git's `sh.exe`,
  which needs `C:\Program Files\Git\usr\bin` on PATH for `basename` etc. From
  a shell without it they fail with exit 127 - the same exit code as the
  never-built-tools problem fixed below, but a different cause.

## 2026-08-05 — `meson test` finally 264/264: the libxml2 shell tests

The three libxml2 shell failures carried along as "pre-existing, unrelated"
since at least 2026-08-01 are fixed. The old explanation in
`feature-parity.md` ("Git-bash cannot execute Windows paths passed as
`C:\...\xmllint.exe`") was wrong.

- Root cause: libxml2's `meson.build` registers
  `test('xmllint shell', sh, args: ['test/scripts/test.sh',
  xmllint.full_path()])` - the tool path is a plain *string argument*, not
  `depends:`. Meson therefore does not know the test needs the executable,
  and a subproject target nothing depends on is not part of `all`, which is
  all `meson test` rebuilds. `xmllint.exe`/`xmlcatalog.exe` were never built,
  hence exit 127 / "No such file or directory". Every other libxml2 test
  passed because `test(check, exe)` there passes the executable itself.
- Fix: both build entry points build the two tools explicitly -
  `build-release.py` `subproject_test_targets()` and `ci/build-win32.ps1`.
  Neither pins the version: the directory name is read from
  `subprojects/libxml2.wrap`. The vendored checkout is untouched (wrap
  extraction would discard edits, and no wrap in this repo carries a patch).
  They are test-only tools and are not linked into mpv.
- Verified: the three tests pass as soon as the executables exist;
  `meson test -C build -t 2` is now 264 OK / 0 Fail. After a
  `meson setup --wipe` plus a bare `ninja -C build mpv.exe mpv.com` they must
  be built once by hand - command in `DOCS/release-build.md`.
- Older entries below still say "3 known pre-existing libxml2 shell
  failures"; those were accurate when written.

## 2026-08-05 — Seeks: seconds of slow motion, from untrimmed post-seek audio

Reported symptom: "after the last seek, video playback was impaired / slowed
down for a brief moment", seemingly at random. The user's perfprofiling
session (`2026-08-05_01-50-21`) showed a `seek reset` followed by ~0.75 s of
`mistimed` events, `av_diff` -0.70 s decaying at ~1 s/s, `drop_repeat` 10/20
and each frame held 11-22 vsyncs. Note when reading `frames.tsv`: `pts_s` is
`vo_frame.pts`, i.e. the *scheduled display time*, not the source PTS - the
77 ms steps in that window are the repeat cadence, not dropped frames. The
video was literally in slow motion, not dropping.

- **Root cause (fork regression, `572459f812` "player: add bounded
  initial-start prefill").** That commit rewrote `get_sync_pts()`'s
  `if (mpctx->video_status < STATUS_READY) return false;` into
  `if (video_status < STATUS_READY && startup_prefill_active) { ... }`. The
  prefill flag is only ever armed at file start, so after a *seek* the branch
  falls through, `video_pts` is `MP_NOPTS_VALUE`, and the function returns
  "PTS known" with no PTS. `ao_process()` then calls
  `mp_aframe_clip_timestamps(af, MP_NOPTS_VALUE, endpts)`, which trims
  nothing: the audio the demuxer produced from the keyframe before the target
  goes into the AO untrimmed, fills the queue long before video has decoded
  the GOP up to the target, and `audio_start_ao()` starts it there.
- Consequence: `last_av_difference` = minus the GOP distance, and
  `handle_display_sync_frame()` answers with `drop_repeat` clamped to
  `num_vsyncs * 10` - ~1/11 speed until audio catches up. Random-looking
  because the size is the distance from the seek target back to its keyframe.
- **Fix**: the prefill exception is now nested inside the
  `video_status < STATUS_READY` branch, which otherwise returns `false` again
  (upstream behavior). Startup keeps its early `next_frames[0]->pts`; every
  other restart waits for a real video PTS and the audio gets clipped to it.
- Measured on `H:\forti\forti1.mkv` (3840x2160 120 fps, AAC), 10 seeks in
  27.6 s: mistimed 75 -> 26 (the rest is the startup transient), vo-delayed
  0 -> 2, DXGI present delays 192 -> 118, worst post-seek `avsync` -1.813 s
  -> -0.022 s. Seek latency unchanged (restart-complete timings within 40 ms
  across the two runs), so the audio no longer waiting on video costs nothing.
- Regression coverage: new hardware-only acceptance case `post-seek-avsync`
  (`TOOLS/lua/d3d12-post-seek-avsync.lua` + `check_post_seek_avsync`). Per
  target it first does a keyframe seek to measure the GOP distance, then the
  exact seek; it requires audio to start within 0.25 s of the target,
  `avsync` to stay within 0.25 s, and at least one target to sit >= 0.30 s
  after its keyframe so a short-GOP fixture cannot pass it vacuously.
  Verified to fail on the pre-fix binary with exactly the GOP distances as
  offsets (-1.804 / -0.855 / -1.911 s vs measured GOPs 1.794 / 0.855 /
  1.907 s). `TestCase` gained an `audio` field; cases still run `--audio=no`
  by default.

## 2026-08-05 — HDR tone mapping: no brightness fluctuation on seeks or flashes

Reported symptom: temporary luminance fluctuations after seeking and at
playback start, plus pumping on rapid brightness changes. Root causes and
fixes (details in `hdr-tonemapping.md`):

- **The seek/startup jump was structural.** `pl_renderer_flush_cache()` drops
  the detected peak, so the frames after every seek were tone mapped from
  static metadata until the first histogram landed, then snapped to it. The
  first measurement after a reset is now consumed synchronously (6-17 ms once
  per reset, on an already submitted dispatch), so frame one is mapped from
  its own peak. `prime_waited` keeps a failed measurement from stalling every
  frame.
- **The old scene-change hysteresis was the pumping.** It smoothstepped
  between "filter" and "snap" on the brightness delta alone, so any mid-sized
  change inside a shot partially bypassed the filter. Replaced by: dead zone
  (`scene_threshold_low`) -> IIR -> hard wall-clock rate limit
  (`--hdr-peak-rise-rate` 25, `--hdr-peak-fall-rate` 10 %PQ/s), and a snap
  only at a *confirmed* scene cut.
- **Cuts are now confirmed spatially.** The peak shader accumulates an 8x8
  block luminance map (two extra atomics per work group); normalized per
  frame, it is invariant to overall brightness, so a flash or fade leaves it
  unchanged while a real cut changes it drastically. Measured separation on
  the 8K fixture: within-shot p99 0.032, real cuts 0.56-1.21; threshold 0.35.
- **Latent use-after-free**: a poll could destroy the peak SSBO while the
  shader that references it was still open (reachable via
  `allow-delayed-peak-detect=yes`). Consumption now requires `buf_armed`.
- Option changes no longer discard the peak: new
  `pl_renderer_flush_frames()` drops only the frame cache.
- Reported values are quantized to 1/1024 PQ, which stops the tone-mapping LUT
  from being rebuilt and re-uploaded every frame.

New acceptance case `hdr-peak-reset-stability` samples the peak mpv actually
uses and fails if it ever moves faster than the rate limit outside a logged
prime/cut; verified to fail with the limits disabled. Full hardware acceptance
35/35, no steady-state performance change against the pre-change binary.

## 2026-08-04 — Code review of the whole d3d12 fork: 12 fixes landed

Full review of every commit on both `d3d12` branches (111 mpv, 13
libplacebo). Findings and fixes, most severe first:

- **The early HDR peak histogram (`PL_PREPARE_PEAK`) had never executed.**
  Three stacked bugs, each silent; details in `d3d12-sync.md`. Short version:
  the shader referenced the descriptor's *requested* name instead of the
  ident `sh_desc()` returns; the prepare pass never acquired the frame, so
  the plane texture was NULL on the hwdec path; and once both were fixed the
  dispatch crashed because it ran without `pass_begin_frame()`. The old code
  also set `PL_RENDER_ERR_PEAK_DETECT` on failure, which disabled the fused
  fallback too - so HDR quietly used static metadata. It no longer does; a
  failed early dispatch just leaves `rr->peak_sig` clear and POST records its
  own histogram. New acceptance case `hdr-early-peak-detect` (hardware only).
- **`vsync_drift_smoothing()` was dead code** for the backends it was written
  for: the confirmed branch reset `in->drop_point = 0` every swap, so the
  function's own `drop_point > 10` guard never passed. Also added
  `vo_vsync_info.skipped_vsyncs_confirmed`, because `present_sync.c`
  (wayland/drm) sets `skipped_vsyncs = 0` to mean "stats valid", not "no
  skip" - keying off the value alone had disabled skip detection there.
  A DXGI-confirmed skip now increments `delayed_count` directly.
- **Pre-stage aliasing.** `rr->pre_tex` is one shared texture but every
  cached frame stored a pointer to it, so a second PRE in the same flip
  handed the newer frame's composite to the older frame's POST, and
  recreating the texture left dangling pointers. Ownership is now tracked
  (`rr->pre_owner`), PRE is limited to one frame per call, and recreating the
  texture invalidates every entry.
- **Prepare-list lifetime.** `pending_prepare` aliased mp_images owned by the
  frame queue across a flip; a frame culled by `pl_queue_update` in between
  left the entry dangling, and `map_frame` frees the image on failure (a
  double free when called outside the queue). Entries now hold their own
  reference with their own `frame_priv`.
- D3D12 backend: `pl_d3d12_wait_fence` could return early because the shared
  `fence_event` is re-armed by timed polls that abandon their registration
  (the fence value is now the authority, in the wait and in both polls);
  `tex_blit` dereferenced a NULL command list; the `num_workgroups` CBV could
  describe bytes past the end of the streaming page.
- Per-frame cost: the prepare scratch target was allocated *and freed* three
  times per flip (a full-size RGBA16F surface); the swapchain re-wrapped its
  backbuffer (2 descriptor heaps + views) every present; the upload page was
  never reused; the split polar downscale regenerated its filter twice per
  frame. All fixed - see `osd-overlay-perf.md` and `renderer-resize.md`.
- `vo->perfprofiling` was a plain pointer written by the VO thread and read
  by the player thread; now atomic with acquire/release.
- `w32_common.c` ran `QueryDisplayConfig` on every window message that
  reached `update_display_info()`; rate-limited to 250 ms.
- `PL_API` on an enum definition (declares no symbol; warns on MSVC and
  under `-Wignored-attributes`).
- Explicitly kept by user decision: the `AVD_FILTER_TIME`/`AVD_RECOVERY_TIME`
  audio-drift constants and `swapchain-depth=6`.
- Reviewed and found sound, no change: the OSD `cache_valid` layer
  (subtitles do not go through `osd_object_get_bitmaps`, `append_ass` renders
  at a fixed timestamp, and external ASS renderers are never reconfigured at
  runtime).

## 2026-08-04 — Shipped default swapchain-depth 2 -> 6 (user decision)

- The user observed depth 6 "just stabilizes everything" with no increased
  GPU load. Assessment: the only costs are a few extra back buffers in VRAM
  (at output resolution) and more queued frames (irrelevant for playback -
  the display still shows frames at their vsync slot and the DXGI estimator
  measures the true present intervals). Depth only adds present-queue slack
  (verified in earlier depth 2/3/4/6 sessions). Safe as the default.
- Changed consistently: compiled-in default (`options/options.c`
  `.swapchain_depth`), `etc/mpv-d3d12.conf`, the acceptance manifest
  (`TOOLS/d3d12-acceptance.py` `SHIPPED_DEFAULT_EXPECTED` - the harness
  checks compiled defaults vs config vs manifest), and the user's installed
  config (`%USERPROFILE%\mpv\mpv\mpv.conf`).
- The depth-2 path remains validated and must keep working (AGENTS.md
  constraint); the default is just deeper now.

## 2026-08-04 — Startup warmup: bounded decode wait (mpv 4705516936)

- The first draw's mix frames that were still decoding used to be skipped by
  the warmup and lazy-filled on the present path, delaying the first presents
  and overshooting the vsync estimate (est 8.8-10 ms during the first
  ~0.5 s). The warmup now gives the not-yet-decoded frames a bounded window
  (150 ms total, blocking `pl_tex_poll` fence wait) to finish before warming
  them; a slow source simply skips the rest and falls back to the old
  behavior.
- User validation of the previous warmup (session 19-33-12): 5 drops / 12
  delayed / 4 mistimed in 17.4 s - all in the first ~0.5 s plus one machine
  hiccup at t=3; steady state 0/0/0 from t=1, est locked 6.95 ms. Best-ever
  result, matching the 15:02 record.
- The residual startup counters are the A/V phase lock (audio device startup
  latency, av_diff 24-31 ms on the user's rig, 70-120 ms on a busy machine),
  which is not video-side-fixable; a core-side change would be needed.

## 2026-08-04 — First fully green CI pipeline (tag v0.41.0-d3d12-ci.20260804-4)

- Run `30928437961` at HEAD (`35ded9f2cc`): build, `meson test`, extended
  WARP acceptance, packaging, and the GitHub release all PASS (1h23m).
  Release assets: `mpv-windows-x86_64.zip` + `d3d12-acceptance.json`
  (prerelease, not latest).
- The runner-side fixes that got CI green: `--skip-cases
  display-fps-override-mismatch` (runner virtual display cannot lock the
  vsync estimator - documented display-state constraint) and the single
  retry of failed functional cases (2-vCPU WARP underrun flake). Both stay
  strict locally: the case still runs on real displays and a deterministic
  regression fails both attempts.
- Local gate re-validated at HEAD before the tag: WARP extended 33/33 PASS
  on the physical display, including the new `output-format-auto-desktop-depth`
  case and the `code_default_errors` compiled-defaults manifest check.
- Cosmetic fix after the green run: the release-notes here-string escaped
  `$tag`, so the published notes contained a literal `$tag`; now
  interpolated (next release run picks it up).

## 2026-08-04 — Startup warmup: compile + fill the cache before the first present

- The first playback start compiled the full 8K pipeline (deband, polar EWA,
  tone map) on the present path (~400 ms measured) and lazy-filled the frame
  cache, causing the drops/delayed/mistimed accumulation in the first
  ~1.5 s.
- Fix (mpv `6405159f81`, libplacebo `7f50f2afb3`): at the first draw_frame
  after reconfig, run the full per-frame pipeline for every frame in the
  first mix whose source decode is already complete, then `pl_gpu_finish` -
  the first present is then a cache hit and the compilation is absorbed
  before the first present. Decode readiness is checked non-blockingly via
  `pl_tex_poll`, which now reflects the d3d12va decode wait
  (`pl_d3d12_release_ex` sets the texture's last_use to the post-wait fence).
- Lessons from failed variants: warming ALL mix frames without the readiness
  check blocked ~476 ms on still-decoding future frames and cascaded into
  556 drops / ~16 s of instability (the poll previously always reported
  ready because the release wait never touched last_use). Warming only
  ready frames is bounded and safe.
- Seeks are deliberately NOT warmed (reconfig only runs per file): seeking
  stays fast, and after a seek the shaders are already compiled so the
  transient is just a frame or two of cold-cache fills.
- Validation: WARP extended 33/33; `meson test` 261/264 (3 known pre-existing
  libxml2 shell failures). 8K60 runs: startup drops improved ~25-30 %
  (35-40 vs 40-48) on a busy machine; the remaining startup counters are
  dominated by the A/V phase lock (audio device startup), which is
  machine-dependent and not video-side-fixable. Steady state unchanged
  (0/0/0 from t=2, est locked 6.95 ms).

## 2026-08-04 — Peak detection fully GPU-measured and same-frame (0 delay)

- The histogram used to be recorded inside the POST phase and consumed
  during that same POST's tone-map build (~1 ms after submission - too early
  for the GPU to have executed it), so the tone map always used the previous
  frame's histogram (1 frame lag).
- New `PL_PREPARE_PEAK` phase (libplacebo `2ffb69e3df`, mpv `f54d891b03`):
  at the start of each flip's prepare work, before POST/PRE, record the
  histogram of the earliest new frame from its raw reference plane in a
  standalone compute dispatch (`pl_shader_detect_peak_tex` samples the plane
  texture directly in the kernel - no intermediate FBO, no scratch, no
  readback). It lands at the head of the GPU queue, completes within ~0.5 ms,
  and is consumed by the next POST's non-blocking poll: the tone map uses the
  same frame's own smoothed peak - zero delay, nothing blocks.
- The fused recording in `pass_scale_main` remains as the lazy-fill fallback
  (cache misses / legacy paths) and is skipped in POST (`peak_early`).
- Micro-opt: removed the redundant `pass_peak_flush` at the scaler's
  `img_tex` site (the tone-map-stage flush + record-time leftover handling
  suffice) - one fewer poll (command-list submit) per frame.
- Validation: WARP extended 33/33; `meson test` 261/264 (3 known pre-existing
  libxml2 shell failures). 35.6 s 8K60 run: est locked 6.95 ms from t=9,
  0/0/0 after t=2, the tone-map pass description shows a measured dynamic
  peak ("spline tone map (507 -> 80)" - not the static metadata), and the
  PEAK dispatch is present in vo-passes. Startup transient unchanged
  (compile + A/V lock - the separate warmup task is still open). User
  confirmed it runs well.
- The measurement is entirely on the GPU; the IIR smoothing/hysteresis and
  the tone-map LUT stay CPU-side (the LUT architecture requires it). That
  remaining CPU work is ~0.1 ms/frame and never blocks.

## 2026-08-04 — Cleanup: stale libplacebo-d3d12 branch removed

- Deleted the local libplacebo branch `libplacebo-d3d12` (was `51ed1628d1`).
  Its only unique commits - `daf5e42662` "EWA polar scaling resize-independent
  and cache DXBC" and `51ed1628d1` "batch texture upload callbacks into the
  open command list" - are exact patch-id equivalents of commits already on
  the pushed `d3d12` branch (`3a884fb590`, `8de1079f56`); no content was
  lost (recoverable via reflog if ever needed).
- Also deleted the mpv remote branch `Oblivionevil/mpvd3d12va:libplacebo-d3d12`
  (was `c01da9e5c3`) after verifying it is 100% residue: it was the CI pin
  source until `27498c2c5d` "ci: pin releases to standalone d3d12 libplacebo"
  moved the release workflow to `Oblivionevil/libplacebo@d3d12`; its entire
  history is contained in that branch (`rev-list --count c01da9e5c3 --not
  d3d12` = 0; libplacebo GitHub d3d12 = `601cf8af25`), so no data loss.
  `Oblivionevil/mpvd3d12va:private/libplacebo-d3d12` (`a838094d67`, a separate
  pushed dev branch based on the deleted one) remains untouched.

## 2026-08-04 — Defaults baked into the binary (user decision); no mpv.conf shipped

- User requirement: the D3D12 defaults must apply with no config file at all
  and with a user config that does not override them - a bare exe copy must
  behave like the shipped config. Implemented as compiled-in option
  defaults: `options/options.c` (vo=gpu-next, video-sync=display-resample),
  `video/out/gpu/video.c` (deband, dither-depth=10, temporal-dither, EWA
  scalers + antiring 0.6 + dscale-blur 0.981251, tscale=sphinx + blur 0.65,
  interpolation, hdr-peak-percentile 99.995, hdr-contrast-recovery 0.1),
  `video/out/gpu/context.c` (gpu-api=d3d12, context stays auto),
  `video/out/gpu/lcms.c` (icc-profile-auto), `video/decode/vd_lavc.c`
  (hwdec=d3d12va, hwdec-codecs=all), `filters/f_decoder_wrapper.c`
  (vd-queue enable/8). swapchain-depth=2 and perfprofiling were already
  defaults.
- `etc/mpv-d3d12.conf` stays as canonical documentation and acceptance
  injection source; build-release.py no longer copies it to mpv.conf next to
  the binary, `build/mpv.conf` was deleted, and the harness
  `exe_dir_default_errors` check was removed. New `code_default_errors()`
  verifies that `mpv --no-config --list-options` defaults match the
  manifest, so compiled defaults and the config file cannot drift.
- Verified: `mpv --no-config` plain run -> gpu-next + d3d12 context,
  R10G10B10A2 swapchain, stats rgb10a2 + srgb (ICC loaded), d3d12va hwdec.
- Supersedes the previous "exe_dir config layer is the default" entry below
  (stale-copy risk); user decided compiled defaults after that.

## 2026-08-04 — Defaults mechanism: exe_dir config layer is the default; stale build/mpv.conf fixed

- Root cause of "defaults not applied" (user still saw gamma 2.2 without a
  manual icc-profile-auto): mpv loads ALL config files and merges them
  (`player/configfiles.c` `load_all_cfgfiles`; priority home > old_home >
  osxbundle > exe_dir > global), so the exe_dir `mpv.conf` IS the binary's
  default config and the user's config only overrides the options it sets.
  But the dev copy `build/mpv.conf` was only refreshed by `build-release.py`
  (release builds), not by `ninja` - it predated the `icc-profile-auto`
  change, so plain `build/mpv.com` runs loaded stale defaults.
  (SUPERSEDED: user decided the defaults must be compiled into the binary -
  see the newest entry.)
- Fix: refreshed `build/mpv.conf` from `etc/mpv-d3d12.conf`; AGENTS.md dev
  loop now smokes the plain run and documents the refresh step
  (`Copy-Item etc/mpv-d3d12.conf build/mpv.conf`); acceptance harness gained
  `exe_dir_default_errors` - the mpv.conf next to the binary is validated
  against the same manifest as the source file, so staleness fails the gate.
- Verified: plain `build/mpv.com` (no flags) loads build/mpv.conf -> D3D12
  swapchain R10G10B10A2, stats rgb10a2 + srgb, ICC profile loaded.
- ~~Known issue: `meson` build.ninja regeneration hangs on this machine~~
  **Corrected 2026-08-06: regeneration is not broken.** It fails - fast, with a
  clear error - when the shell is missing part of the toolchain PATH that
  `build-release.py` constructs. The failure surfaces deep inside a CMake
  subproject (aom: `CMAKE_ASM_NASM_COMPILER "nasm" is not a full path and was
  not found in the PATH`), which reads like a CMake problem rather than an
  environment one. With the full env (`.tools`, `.tools/rustup-cargo`,
  `.tools/nasm/nasm-2.16.03`, LLVM, cargo prepended; Git `usr\bin` appended;
  `CC`/`CXX`/`OBJC`/`OBJCXX=clang-cl`, `*_LD=lld-link`, `WINDRES=llvm-rc`,
  `SYSTEM_PROCESSOR=AMD64`, `MESON_RSP_THRESHOLD=30000`) it completes normally
  and a full rebuild follows. **`meson.build` may be edited.** Never hand-edit
  `build/.ninja_log` to dodge it.

## 2026-08-04 — Display color detection: desktop-aware 10-bit swapchain + icc-profile-auto default

- Auto swapchain format now follows the desktop bit depth
  (`video/out/d3d12/context.c` `auto_output_color_bits`): with
  `--d3d12-output-format=auto`, a >8-bit desktop (DXGI_OUTPUT_DESC1
  BitsPerColor, e.g. NVIDIA "10 bpc") requests `color_bits=10`, so libplacebo
  picks R10G10B10A2 (device support still checked, falls back to RGBA8).
  Mirrors the legacy D3D11 auto path. Fixes the stats "rgba8" report on
  10-bit desktops; dithering now really targets 10 bits (`color_depth()` =
  min(monitor, swapchain) = 10).
- Shipped defaults (`etc/mpv-d3d12.conf`) now enable `icc-profile-auto`:
  loads the display's associated ICC profile (msovideo_srgb / novideo_srgb
  clamp profile; "Report sRGB gamma" => TRC is the sRGB piecewise EOTF) and
  renders through its exact TRC/primaries. Stats Transfer then shows "srgb"
  instead of gamma2.2/bt.1886. Per-present cost: one `pl_icc_encode` 3DLUT
  pass (~0.3 ms p95 at 8K). ACM caveat documented (ACM on => disable
  icc-profile-auto; no clean per-display ACM API exists - do not add registry
  heuristics).
- Acceptance: new case `output-format-auto-desktop-depth`
  (`check_auto_swapchain_format` post-check; WARP fallback tolerated),
  manifest `SHIPPED_DEFAULT_EXPECTED` += icc-profile-auto. WARP 33/33 PASS
  and hardware functional cases 33/33 PASS (incl. new case); meson test
  262/264 (2 pre-existing libxml2 shell failures, exit 127, env-only).
- Harness/AGENTS.md: new `--no-benchmarks` flag (full mode without timed
  profiles); the agent gate is the functional matrix only - **benchmarks are
  never run automatically, the user runs manual benchmarks themselves**
  (AGENTS.md "Benchmarks are manual"). One manual 30 s run
  (`build/manual-bench-icc-on.json`, helper `build/manual-bench.ps1`) passed
  0/0/0 with p95_frame_interval_ratio 0.787. Open: confirm depth-2 8K60 HDR
  headroom with ICC enabled via manual benchmark.

## 2026-08-04 — Peak regression root-caused and fixed: histogram consumed asynchronously

- The peak-detection shader-signature fix `cf2bbe8166` (15:25) restored the
  early pre-deband histogram path — and with it a **12-18 ms synchronous
  readback stall per fresh frame** (the flush drains the whole GPU queue:
  previous POST + queued decodes) plus a per-frame 265 MB RGBA16F scratch
  (re-created every frame) and ~1.5-2 ms extra GPU. The 15:27 user session
  collapsed: 1299 drops / 2278 delayed / 1301 mistimed, est_interval
  15-42 ms, presents every 2-10 vsyncs, gpu peak 145 ms.
- **The 15:22 full hardware acceptance run was NOT environment pollution.**
  It used the peak-fixed binary and shows the same signature (display
  20.95 Hz, 2545 dropped, 2591 mistimed, gpu peak 145.6 ms, audio
  underruns). The "idle machine re-run" conclusion below is wrong.
- Mechanism: mpv submits POST(N-1) before PRE(N) in `prepare_frames_ahead`,
  so any early-histogram dispatch sits behind POST(N-1)+T(N-1) in the queue
  and a synchronous readback in the present path always drains it. The
  depth-2 8K60 pipeline is already at ~88 % GPU (PRE 7.7-8.1 + POST
  6.3-6.9 ms per frame), so the extra pass tipped it into a death spiral.
- Fix (libplacebo `601cf8af25`, mpv docs `ca7a15324b`): removed the early
  pre-deband path. The histogram is recorded in `pass_scale_main` (POST)
  from the full-res debanded composite and lands in its own dispatch
  (submitted by `img_tex` before the scaler), so it is ready one flip
  later. `pl_peak_detect_flush` now polls with timeout 0 and NEVER blocks;
  an in-flight buffer is kept for the next call and consumed-or-dropped by
  the next `pl_shader_detect_peak`. Peak state lags 1-2 frames (invisible
  under IIR smoothing); the present path never stalls; no scratch churn.
  `allow-delayed-peak-detect` now only controls the FBO indirection.
- Validation (35.7 s, shipped defaults, 8K60 HDR, monitor in SDR mode):
  est locked 6.95-7.16 ms, presents 6.95-7.08 ms, 144 fps, 0/0/0 after
  t=8 s (one self-recovering machine hiccup at t=11.5, 6 single-vsync
  present delays at t=28-32). User confirmed fixed manually. Dynamic peak
  verified in the shader dump (`pl_shader_detect_peak` present, no scratch
  recreation, no readback errors). HDR visual A/B with the dynamic peak
  still recommended (only static peak was validated visually before).

## 2026-08-04 — CI run 2: vsync skip worked; WARP underrun flake handled via single retry

- Tag `v0.41.0-d3d12-ci.20260804-2` (commit `ad342139f2`): build + `meson
  test` PASS; `--skip-cases display-fps-override-mismatch` worked (SKIP
  recorded in the report), but `interpolation-oversample` failed with one
  `Render queue underrun` at 15.8 s. The runner is a 2-vCPU Windows
  image rendering WARP in software - an isolated underrun under transient
  CPU contention, not a renderer regression (run 1 passed that case; local
  physical display passes 32/32).
- Fix: functional cases are retried once by default
  (`run_case_with_retry` in `TOOLS/d3d12-acceptance.py`); the first
  attempt's failures are recorded as `"retried": true` / `"first_failure"`
  in the report, and `--no-retry` disables it for debugging. A deterministic
  regression still fails both attempts.

## 2026-08-04 — Depth-2 deep fix (in progress): frame-cache pre-fill + early peak histogram

- Goal: make `swapchain-depth=2` hold 8K60 HDR on the 144 Hz rig (depth 3 works
  today). Mechanism analysis (from depth-3/2 session data): at depth 2 the VO
  thread's per-cycle non-acquire work must stay well under one vsync (6.94 ms);
  the fresh-frame pipeline (deband + EWA + tone map, ~12-14 ms GPU) plus the
  synchronous peak-readback wait (~6.5 ms of deband at 8K) far exceeds that, so
  the fresh present misses its grid slot.
- Design (implemented; commit pending at the time of writing):
  1. libplacebo `pl_render_image_prepare()`: runs a frame's per-frame pipeline
     into the frame cache WITHOUT touching the target; cache entries are
     protected from GC (`keep` flag) until the first mix uses them.
  2. mpv gpu-next: pushes capture the queue signature (`pl_queue_push` now
     returns it); `flip_page` pre-renders newly pushed frames right after the
     present and flushes immediately, so the 12-14 ms fill overlaps the present
     queue drain instead of stalling a present.
  3. mpv vo.c: request the next frame at `num_vsyncs < 3` (was < 1) so the
     renderer knows the frame ~2 vsyncs before its window.
- First field attempt (user build, session 04-10-39, depth 2) collapsed:
  600 drops / 2707 delayed, `flip` p95 33 ms. Root cause: the prepare includes
  the synchronous peak readback, which waits for the deband+histogram dispatch
  (~6.5 ms at 8K) - the flip_page block exceeded the vsync budget.
- Fix (implemented): record the HDR peak histogram from the RAW (pre-deband)
  luma plane in a dedicated early dispatch (`hdr_update_peak_early` in
  pass_read_image), flushed immediately. The readback then only waits for the
  cheap sampling dispatch instead of the deband. Semantics are equivalent for
  the luminance percentiles (YCbCr luma replicated across RGB; the RGB->Y
  coefficients sum to 1); the tone map still uses the current frame's
  synchronous peak. The scratch FBO slot is released for reuse.
- Second field attempt (user build, session 14-27-00, depth 2): the collapse
  is gone (5/3/5 over 50 s, rnd p95 1.25 ms, flip p95 3 ms) but the sample
  stream locked at ~138 Hz (est ~7221 us, jitter 0.262) instead of 144 Hz:
  2.3% of boundaries are still missed. Root cause: at depth 2 the background
  fill must complete within ~13.2 ms of its submission (the first redraw
  after the fill lands 13.9 ms later and its render waits for the fill), but
  the fill (fresh pipeline 11.86/12.31/13.20 avg/p95/max + the ~1.5 ms early
  histogram) exceeds that in its tail. The DXGI estimator stays correct
  (143.95 Hz); mpv's lqdt sample stream averages the missed boundaries up.
- The half-resolution early-histogram sampling was REVERTED (the user forbids
  ANY resolution reduction, ever) and the measured gap rate did not move
  anyway (the fill is dominated by the two polar-EWA passes: chroma upscale
  ~6.15 ms avg / max 6.56, polar downscale ~5.18 ms avg / max 5.59, per the
  per-pass data in the benchmark JSON - the histogram was ~0.2-0.5 ms).
- A redraw-ahead attempt (pre-render the first redraw after the fill into the
  second swapchain buffer) was also REVERTED: the field test (session
  14-49-13) collapsed (35.6 % missed boundaries, flip p95 33 ms) because the
  flip_page's added work (the ahead-render's swapchain acquire + the fill
  readback with the fills backing up on the GPU) blocked the VO thread past
  the vsync budget.
- Structural fix (implemented): SPLIT the frame-cache fill across two flips
  so neither submission exceeds the depth-2 budget:
  - PRE (`PL_PREPARE_PRE`): deband + chroma-EWA + color decode + peak
    histogram -> the renderer's dedicated pre-stage texture (~7.7-8.1 ms
    GPU), run at the flip where the source frame is pushed (~2 vsyncs before
    its window). The peak readback (full-res) is flushed here.
  - POST (`PL_PREPARE_POST`): polar downscale + feature + ortho + tone map ->
    the frame cache (~6.3-6.9 ms, no readback), one flip later, before the
    frame's first redraw.
  - This requires the source frame pushed ~2 vsyncs early, i.e. the decoder
    queue: `vd-queue-enable=yes` + `vd-queue-max-samples=8` are now in the
    shipped defaults (`etc/mpv-d3d12.conf`) and were added to the user's
    installed config.
  - The mix's lazy-fill path and `PL_PREPARE_FULL` are unchanged.
- Expected field profile at depth 2 if it holds: `flip` ~0.2-2.5 ms, fresh
  draws (`rnd`) ~0.15 ms, est_interval ~6945 us, jitter < 0.05, 0/0/0 after
  the startup transient.
- WARP acceptance caught a real bug in the early histogram: the path called
  `sh_require(SIG_COLOR)` before `pl_shader_sample_direct` (which expects
  SIG_NONE), so `pl_shader_detect_peak` failed and peak detection was
  silently DISABLED (tone mapping fell back to the static metadata peak) -
  fixed in cf2bbe8166. This also means the earlier field sessions ran with
  the static peak; the HDR quality should be re-verified visually with the
  fix.
- Status: WARP extended 32/32 at the new depth-2 defaults; the user
  validated the full 8K60 HDR clip manually (no additional mistimed/delayed
  frames after the startup transient). Full hardware acceptance was attempted
  but the run was polluted by concurrent desktop activity (test windows now
  force-focus on the working desktop; the present path showed occlusion-style
  stalls: flip up to 661 ms, presents up to 2.5 s apart, DXGI measured
  54-144 Hz while rnd stayed healthy at p95 2.75 ms). Re-run the gates on an
  idle machine. **CORRECTED (see the entry above): that run used the
  peak-fixed binary and failed with the same synchronous-readback regression;
  it was not desktop pollution.**

## 2026-08-04 — First CI acceptance run: build+tests green; vsync case skipped on runners

- CI validation tag `v0.41.0-d3d12-ci.20260804-1` (commit `be49e27ac`): the
  build step (including the previously failing subrandr cargo link) and
  `meson test` now PASS on the runner. Local gates also green: build,
  feature verify + parity gate, `meson test` 261/264 (3 known pre-existing
  libxml2 shell failures), WARP extended 32/32 on the physical display.
- The only CI failure was `display-fps-override-mismatch`:
  `estimated 54.097 Hz diverged from reported 64.000 Hz` + missing measured
  rate - the GitHub runner's virtual Microsoft Basic Render Driver display
  has no lockable vblank, so the vsync estimator cannot converge. This is
  the documented display-state constraint (AGENTS.md names this exact case),
  not a regression; 31/32 cases passed on the runner.
- Fix: `--skip-cases SUBSTR[,SUBSTR...]` added to `TOOLS/d3d12-acceptance.py`
  (skipped cases recorded as `"skipped": true`, exit 0); the CI workflow
  passes `--skip-cases display-fps-override-mismatch` with a comment. The
  case stays fully covered by local WARP/hardware runs on real displays.

## 2026-08-04 — CI parity failures root-caused; Git link.exe PATH shadowing fixed

- All nine `windows-release-on-tag` CI runs (tags `v0.41.0-d3d12-ci.20260803*`)
  failed; each was a Wave-1/Wave-2 parity dependency-materialization gap
  between a fresh checkout and the local tree, fixed one per run by the `ci:`
  commits (rubberband dep exposure, SRT/oneVPL materialization, OpenAL wrap
  prefetch/patch, FFmpeg materialization before compat patches, AMF header
  root, Opus before clang-cl, Rubber Band header export). HEAD contains all
  of those; the workflow runs the same `build-release.py` as local.
- Run 9's failure (subrandr cargo) was the last and is a latent LOCAL bug:
  rustc's MSVC tool lookup (`find-msvc-tools`) takes the FIRST `link.exe` on
  PATH whenever `VCINSTALLDIR` is set. `build-release.py` and
  `TOOLS/enter-dev-shell.ps1` prepended `C:\Program Files\Git\usr\bin`
  (coreutils `link.exe`) ahead of the MSVC dirs -> every Rust build script
  linked with `/usr/bin/link` and failed (`extra operand`). Reproduced with a
  temp crate under the exact script env with both the CI nightly
  (`1.99.0-nightly 11177f223 2026-08-02`) and the local default
  (`73dc9167f 2026-08-01`); nightly-independent. Local builds were masked by
  stale cargo outputs only (`xtask.exe` 00:22 predates the `git_usr` prepend
  added 01:17 in `9c65c85673`; the 02:53 `subrandr.lib` copy did not re-link;
  the stamp was missing so the next ninja run would have re-run cargo).
- Fix: Git's `usr\bin` is appended AFTER the MSVC toolset dirs
  (`append_path` in `build-release.py`, `Add-PathIfExists-Append` in
  `enter-dev-shell.ps1`); both entry points fail fast with "PATH shadowing
  detected" if `link.exe` resolves to Git's copy. Rust nightly pinned in
  `rust-toolchain.toml` (`nightly-2026-08-03`); the CI workflow installs the
  pinned toolchain instead of `rustup default nightly`.
- Regression note: the fontconfig/wayland/sdl2/gperf "Exception" lines in CI
  logs are optional-dependency probes that also appear in the local
  `build/meson-logs/meson-log.txt` ("buildable: NO (disabling)") - not
  CI-specific failures.

## 2026-08-04 — CORRECTION: "GetLastPresentCount stuck" was a profiling-TSV artifact; depth-2 starvation is the real 8K60 issue

- All 17 sessions under `%USERPROFILE%\mpv\perfprofiling\`
  re-analyzed with the corrected `frames.tsv` layout (see below):
  `dx_submit_count` (= GetLastPresentCount) RAMPED in every session
  (e.g. 03-12-03: 1..2088). It was never stuck. The previous root-cause #7
  misread `dx_relocks` (0/1, mostly 1) as `dx_submit_count` and
  `dx_phase_us` (1..6942) as `dx_present_count`, because the TSV header
  lists 33 columns while the writer emitted 31 with four type-broken
  fields and two dropped columns (delayed_total, more_frames).
- The deadline fallback (4b5beb8d57) never fires in practice: `queued =
  submit - (present + sync_refresh - present_refresh)` stays ~2 because
  SyncRefreshCount/PresentRefreshCount are cumulative adapter counters on
  this rig (e.g. 3,750,354) and nearly cancel, and submit ≈ present + 2.
  Keep the commit as a defensive guard; its rationale is superseded.
- Real 8K60 issue = depth-2 present-queue starvation: fresh-frame pipeline
  (deband + EWA upscale + peak detect + downscale + tone map) renders
  11.6 ms avg / 12.15 ms p95 / 13 ms max (vsync ratio 2.34, 0.728 of the
  16.67 ms budget). Depth 2 fails in every build era (est drifts to
  7.1-9.3 ms, jitter 0.22-0.80, VO 116-138 fps, counters 10s-100s); depth 3
  holds (pre-fork sessions 01-02-25/01-03-07/01-09-24: 1-7 delayed over
  25-57 s); depth 6 (02-23-15) best-ever 1/2/1 with est 6949.8 us /
  jitter 0.029. The 4K120 clip at depth 2 (00-24-52) is clean 0/0/0.
- Automated validation (fallback build, shipped defaults depth 3, via the
  then-current virtual-desktop wrapper): WARP extended 32/32 PASS; full
  hardware 8K60: 26/26 functional PASS, baseline PASS, quality PASS
  (0/0/0 after 5 s warmup, GPU p95 72.8 % of budget, est ~6988 us,
  jitter avg 0.028); startup profile FAIL (3 drops / 2 delayed / 1 mistimed
  in the first ~1.1 s - initial A/V-lock + pipeline-fill transient; every
  counter event in all three profiles occurs < 1.1 s).
- Depth-2 A/B via harness benchmark-only (`--swapchain-depth=2`): baseline
  92/117/96, quality 184/107/185 (display-resample never locked), startup
  7/5/4 - matches the user's manual depth-2 field runs (03:28/03:29:
  92/1502/98, 53/974/58). Recommendation: keep `swapchain-depth=3` shipped;
  the user's installed mpv.conf depth 2 should move to 3 for 8K60.
- Perfprofiling writer fix (`video/out/perfprofiling_writer.c`, pending):
  base line emits 23 fields with correct printf types (vsync_dur_us and
  skipped_vsyncs as %lld, est_interval_us %.3f, jitter_pct %.4f,
  drop/delayed %lld, more_frames %d; before, 4 fields were int-vs-double
  UB and two columns were dropped) -> rows with DXGI data now have 33
  fields matching the header. Per-row est_interval_us/jitter_pct were
  garbage before (e.g. -4616189618054758400 = bit pattern of -1.0 read as
  int64); summary.txt was always correct (aggregated in C).
- Harness change same day: virtual-desktop spawn machinery removed
  (commit be001bf0bc); acceptance runs `TOOLS/d3d12-acceptance.py` directly
  with forced-foreground windows on the working desktop. All acceptance
  runs above used the old wrapper; re-run gates with the new invocation.
- Open: startup benchmark transient (no hardware baseline before this
  session - decision needed); `meson test` and the release gate not yet
  run this session.

## 2026-08-04 — Virtual-desktop spawn machinery removed; forced foreground/focus policy

- User decision: the virtual-desktop test-window machinery "does not work and can
  potentially ruin the results". Deleted `TOOLS/virtual-desktop-lib.ps1`,
  `TOOLS/spawn-on-virtual-desktop.ps1`, `TOOLS/d3d12-acceptance-virtual-desktop.ps1`
  (SetVirtualDesktopId relocation + SW_SHOWMINNOACTIVE/SW_SHOWNOACTIVATE restore).
- New policy: mpv test windows open on the working desktop with normal Windows activation
  (forced foreground + focus); no `--window-minimized=yes` start, no relocation, no focus
  suppression. Acceptance runs go through `TOOLS/d3d12-acceptance.py` directly
  (`--mpv build/mpv.com --mode warp --extended --timeout 180 --output
  build/d3d12-acceptance.json`).
- `TOOLS/lua/d3d12-lifecycle.lua` simplified: the pre-restore dance for a minimized start is
  gone; it drives a real minimize -> restore -> fullscreen sequence from a normal start.
- `D3D12_ACCEPTANCE_EXTRA_MPV_ARGS` stays as a generic (default empty) debugging hook in
  `TOOLS/d3d12-acceptance.py`.
- Docs updated: `AGENTS.md` (dev loop + gates + "Window and focus policy"), `DOCS/d3d12.md`,
  `DOCS/release-build.md`, `HANDOFF.md`, `llm-wiki/overview.md`, `llm-wiki/perf-profiling.md`.
  The old wrapper teardown check ("Active virtual desktop changed unexpectedly") is gone.
- Entries below dated 2026-08-02/2026-08-03 describing the virtual-desktop mechanism and the
  "virtual desktop 2" user requirement are superseded history.

## 2026-08-04 — 8K60 HDR playback: decode-fence stalls root-caused; decoder queue fix

- User report: 8K60 HDR (AV1 P010, bt.2020/PQ) on the 144 Hz rig showed
  mistimed/delayed/dropped frames while GPU and decoder load stayed low.
  `perfprofiling` showed one 13-20 ms draw per video frame (~60/s, i.e. one
  per 60 fps source frame), ~1 Hz 2x present-interval outliers, VO thread
  ~100 % busy, and the sample-stream estimate polluted (est ~7085 us, jitter
  ~0.2 at depth 2). A clean 4K120 session (ratio 1.2) had none of this.
- Root cause (code-verified): the d3d12va mapper
  (`video/out/d3d12/hwdec_d3d12va.c` `mapper_map`) issues a GPU-side wait on
  the frame's decode fence (`pl_d3d12_release_ex` -> `ID3D12CommandQueue_Wait`)
  for every mapped frame. With the default synchronous on-demand decode
  (`vd-queue-enable=no`), the decode of the frame about to be rendered was
  submitted only moments earlier, so the DIRECT render queue stalls for the
  remaining decode time of every fresh frame (13-20 ms per 8K60 AV1 frame).
  This is invisible as GPU load (3D engine idles on the fence), as decoder
  load (just-in-time, not saturated), and is invariant to swapchain depth
  (verified 2/3/4: identical draw distributions). The stall bursts the VO
  thread and starves the present queue at fractional vsync ratios (depth 2
  -> periodic missed vsyncs; depth 3 -> covered by slack).
- Fix (shipped defaults): `vd-queue-enable=yes` + `vd-queue-max-samples=8`
  (decoder thread runs ahead; decode fences are signaled before the renderer
  maps frames; the sample cap keeps the D3D12VA surface pool bounded).
  `swapchain-depth=3` stays as present-queue slack for residual overruns;
  depth 2 may suffice again with the queue enabled.
- Diagnostics: new perfprofiling event `decode-behind` (rate-limited 1/s) +
  verbose log when a frame's decode fence is not signaled at map time.
- Validation so far (no automated runs this session; user tests manually):
  depth A/B on the 8K clip: depth 2 -> 12 delayed in 22 s (audio: 15 drops,
  A-V oscillating); depth 3 -> 0/0/0, est interval locked 6945.9 us, jitter
  0.000, A-V 0.000 (audio on and off). WARP extended 32/32 with the depth-3
  config before the vd-queue change. The full hardware benchmark with that
  config failed (window-restore flailing in the harness + polluted sample
  stream, est 46-57 Hz); the vd-queue change is NOT yet acceptance-validated.
- D3D11 on the same clip is separately broken (DXGI estimator aliasing to
  216 Hz, catastrophic drops at any depth) - out of scope per owner decision.

## 2026-08-04 — Correction: steady-state stalls are NOT the decode fence; vd-queue reverted

- Field runs with the decode-behind diagnostic + `vd-queue-enable=yes`
  (session 01-54-39) disproved the decode-fence theory for steady state:
  `decode-behind` fired exactly ONCE (right after a mid-run seek), while the
  13-20 ms draws stayed at 60/s (one per video frame, vsync-quantized to
  ~2/2.8 vsyncs, invariant to swapchain depth 2/3/4). The decoder queue
  REGRESSED steady state: missed-vsync rate went from ~0.13/s (01-49-27,
  depth 2, no queue) to ~1.4/s, and startup/post-seek transients got worse
  (est 7.4-9.3 ms, jitter 0.3-0.7 for seconds). vd-queue is NOT in the
  shipped defaults and was removed again from the user install.
- The long draws are a display-quantized wait that is neither GPU compute
  (load < 80 %), nor decode fence (diagnostic clean in steady state), nor
  swapchain-depth-bound. To attribute it, perfprofiling gained a draw-phase
  breakdown: new `acq_us` (pl_swapchain_start_frame), `osd_us` (OSD overlay
  update), `rnd_us` (pl_render_image_mix) columns in frames.tsv and summary
  metrics. The next field run at any depth shows where the 13-20 ms goes.
- Diagnostics keep: `decode-behind` event + verbose log (fires only when the
  decoder really is behind, e.g. after seeks) and the vd-queue option remains
  available for the seek-recovery case; it is just not shipped by default.

## 2026-08-04 — Root cause found: synchronous peak-detection readback serializes the render pipeline

- The draw-phase instrumentation (acq/osd/rnd columns) attributed the
  13-20 ms per-frame draw to `rnd` (`pl_render_image_mix`); `acq` was small
  (avg ~1.5 ms, p95 6.75 ms) and depth-invariant. Depth 6 gave 1/2/1 in
  28.8 s (only present-queue slack; `rnd` unchanged), proving the stall is
  not the swapchain acquire.
- Root cause (code-verified in the libplacebo fork): HDR peak detection
  writes a histogram SSBO and then `update_peak_buf(force=true)` performs
  `pl_buf_copy` + `pl_buf_read` on every fresh frame. On D3D12,
  `pl_d3d12_buf_read` waits on the GPU fence (`pl_d3d12_wait_fence`), and
  the copy is queued behind the previous frame's passes - so the CPU blocks
  for the previous frame's remaining GPU work (13-19 ms at 8K EWA) on every
  fresh HDR frame. The pipeline is CPU-GPU serialized: GPU load reads below
  80 % because the GPU idles while the CPU is blocked/recording.
- Attempted fix, REVERTED: enabling `allow-delayed-peak-detect=yes` (plus a
  fork change making `pl_shader_detect_peak` respect the delay) measurably
  degraded HDR/tone-mapping quality (the delayed path drops unread
  histograms, leaving the IIR-smoothed peak stale on transitions). The
  shipped defaults keep `allow-delayed-peak-detect=no` (mpv default,
  current-frame peak) and the fork change was reverted.
- Proper fix (planned, not yet implemented): keep the synchronous
  current-frame peak, but queue the histogram->readback copy immediately
  after the histogram dispatch (inside the writing frame) instead of at the
  start of the next frame. The readback then only waits for the histogram
  pass (~1-3 ms) instead of the previous frame's whole render (13-19 ms).
  Requires a renderer/shaders change in the libplacebo fork (lifecycle of
  the peak SSBO/readback) plus validation by manual field runs.

## 2026-08-04 — Implemented: peak-histogram flush right after its dispatch (fork 9cba1f598e)

- libplacebo fork change (commit 9cba1f598e): the HDR peak histogram is now
  recorded before the scaler (all scale directions; it measures the debanded
  source image, which the upscale path already did) and consumed by the new
  `pl_peak_detect_flush()` right after that dispatch is submitted, instead of
  being read at the start of the next frame. On D3D12 the readback copy is
  now queued behind only the histogram's own dispatch (~6 ms deband at 8K)
  instead of a whole previous frame (13-19 ms).
- The tone mapping still uses the synchronous current-frame peak (in fact
  0-frame lag now, since the flush happens mid-frame before the color-map
  pass) - the delayed mode remains rejected for quality and is not enabled.
- Expected field result (user tests manually): `rnd` drops from 13-19 ms to
  ~1-6 ms per fresh frame, the VO thread gets large slack, depth 2 should
  hold on its own, and the HDR quality is unchanged (source-domain peak,
  same percentile/smoothing).
- Native HDR (HDR display): the peak detection is skipped entirely (no tone
  mapping), so this sync never existed there; the factors that matter for
  native HDR are the EWA render cost and the present-queue slack
  (swapchain-depth), which the shipped defaults already cover.

## 2026-08-04 — GetLastPresentCount can be stuck; deadline fallback added

- Field run 03-01-42 (fork fix active, depth 2) got WORSE (22/407/28) even
  though `rnd` p95 dropped 13 -> 8 ms. Root cause found in the profiling:
  `dx_submit_count` (= GetLastPresentCount) was stuck at 1 for the whole
  session while `present_count` advanced to thousands. The D3D12 deadline
  formula `queued = submit - (present + sync_refresh - present_refresh)`
  then computes ~ -5000, hits the `queued < -64` guard and the context
  silently falls back to mpv's wall-clock deadline - the display-sync
  estimator chases the render cadence instead of the display grid, and any
  render jitter (e.g. the fork's mid-frame flush) produces the recurring
  ~1 Hz av_diff/drop cycle. GetLastPresentCount advanced in the earlier
  sessions (00-24/00-25/01-49/01-54) and was stuck in 02-22/02-23/03-01;
  cause of the flakiness not yet pinned (driver/swapchain state), but the
  deadline must not depend on it.
- Fix: both D3D12 and D3D11 contexts now fall back to the configured frame
  latency (`swapchain-depth`) as the queue depth when the computed depth is
  out of the sane range. The deadline stays anchored to the fresh
  SyncQPCTime (the true display grid) with only a constant phase offset.
  Rate-limited verbose log when the fallback engages.
- Status: NOT yet field-validated (user tests manually). Expected: the
  sample stream locks to the real display rate even with a stuck
  GetLastPresentCount, est_interval converges to ~6945 us with low jitter,
  and the fork fix's reduced render stall translates to clean counters at
  depth 2.

## 2026-08-03 — Perf profiling (perfprofiling) default-on

- New `--perfprofiling` option (default yes, also in `etc/mpv-d3d12.conf`):
  every run writes `perfprofiling/<ts>/` (frames.tsv, events.jsonl,
  summary.txt) next to the mpv binary; `perfprofiling=no` disables.
- Implementation: `video/out/perfprofiling.{c,h}` - binary records into a
  ring, dedicated below-normal-priority writer thread does all I/O (no VO
  thread stalls, full ring drops records instead of blocking). Hooks in
  `vo.c` (frame phases, vsync state, queue hand-off, events), D3D12/D3D11
  contexts (DXGI sample per get_vsync), `player/video.c` (mistimed events).
- Validation: WARP extended acceptance 32/32 with profiling on (one
  `ewa-resize-no-recompile` flake in a loaded batch, passes in isolation and
  on re-run); meson test 261 OK (3 pre-existing libxml2 failures); smoke
  runs 144 Hz: measured 143.9x vs nominal 143.964 Hz, jitter 0, 0/0/0.
- Fixed during validation: phase conversion used the vsync duration instead
  of the QPC frequency (garbage 100-900 ms phases); first DXGI reset event
  swallowed by the `INT64_MIN` sentinel subtraction; `perfprofiling_init`
  had no option check (dirs created despite `=no`).
- Acceptance A/B on a loaded machine (user media/browser active): full WARP
  matrix passed 32/32 in 3 of 6 profiling-on batches and 3/3 profiling-off
  batches; the flakes rotate between the two 0.3s window-scale settle cases
  (`ewa-resize-no-recompile`, `renderer-decoder-window-lifecycle`) and pass
  in isolation (8/8 with profiling on). The harness throws "Active virtual
  desktop changed unexpectedly" at teardown in 100 % of full batches,
  profiling on AND off - the active desktop is switched mid-run by something
  external (window activation on the test desktop is the suspected trigger),
  which plausibly stalls the settle windows. Writer thread verified at
  THREAD_PRIORITY_BELOW_NORMAL; ring buffers are not zeroed; fflush
  rate-limited to 4/s. Re-run the official gate on an idle display.

## 2026-08-03 — Shipped defaults, focus-safe virtual-desktop spawn, vsync case hardening

- Shipped defaults: `etc/mpv-d3d12.conf` is copied to `mpv.conf` next to the binary by
  `build-release.py`; Windows loads it via the `exe_dir` config path. Acceptance injects the
  same file (parsed to CLI options) into every case and validates it against a manifest; the
  baseline/startup benchmark profiles assert the recorded renderer options equal the file.
- Focus-safe spawn: `TOOLS/virtual-desktop-lib.ps1` + `spawn-on-virtual-desktop.ps1` +
  rewritten `d3d12-acceptance-virtual-desktop.ps1`. No virtual-desktop switch ever (the switch
  steals focus from fullscreen games); mpv starts with `--window-minimized=yes`
  (SW_SHOWMINNOACTIVE), the window is relocated via `SetVirtualDesktopId` and restored with
  SW_SHOWNOACTIVATE. Verified with Heroes of the Storm foreground: HWND unchanged through a
  full 32-case WARP run. Lifecycle Lua now forces a real minimize/restore transition.
- Acceptance env hook: `D3D12_ACCEPTANCE_EXTRA_MPV_ARGS` appended to every mpv command;
  `--case-filter` added for targeted case runs.
- vsync case root cause: `display-fps-override-mismatch` failed on desktop 1 because the
  context estimator never locked there; the `measured` log line was only emitted on re-lock
  (`est == 2`). The context now logs the measured rate at every (re)lock deterministically
  (`video/out/d3d12/context.c`); the case geometry is 1:1 (320x180) so WARP keeps up with
  the display rate under the shipped defaults. Passes with an idle display (measured
  143.968 Hz vs reported 143.963 Hz); fails while a fullscreen G-Sync game runs on the same
  monitor (display in variable-refresh mode) - documented constraint, not a regression.
- Validation: WARP extended 32/32 with shipped defaults + new spawner on an idle display;
  hardware/full gate pending until the display is idle (user gaming).

## 2026-08-03 — Shipped defaults config + acceptance injection

- New `etc/mpv-d3d12.conf` is the canonical shipped-defaults file: `build-release.py` copies it
  to `mpv.conf` next to the binary (build dir + release zip); Windows loads it via the `exe_dir`
  config path. Contains `vo=gpu-next`, `gpu-api=d3d12`, `hwdec=d3d12va`, `hwdec-codecs=all`,
  deband, `dither-depth=10`, `temporal-dither=yes`, sigmoid/linear/correct-downscaling,
  EWA-Lanczos scale/cscale/dscale with anti-ringing 0.6 and `dscale-blur=0.981251`,
  `display-resample` + interpolation + `tscale=sphinx` (blur 0.65), `hdr-peak-percentile=99.995`,
  `allow-delayed-peak-detect=no`, `hdr-contrast-recovery=0.1`. User config and CLI override it;
  `--no-config` disables it; code-level auto-probe order unchanged.
- `TOOLS/d3d12-acceptance.py`: every case and benchmark now injects the file (parsed to CLI
  options after `--no-config`), validates it against an expected manifest before any case runs,
  and the baseline/startup benchmark profiles assert the recorded renderer options equal the
  file's scaler/interpolation settings (startup profile no longer hardcodes them). Quality
  profile keeps its explicit heavy overrides (antiring 0.8, tscale mitchell, bt.2390).
- `build-release.py` build()/verify()/package() now copy and check `mpv.conf`.
- Docs: `DOCS/d3d12.md` "Shipped defaults" section; AGENTS.md dev-loop smoke test uses
  `--include=etc/mpv-d3d12.conf`.
- Validation: WARP extended acceptance 32/32 with defaults injected (see run below).

## 2026-08-03 — 240 Hz field feedback: VRR misdetection + mistimed-frame hardening

- User's 240 Hz HDR system: the refresh-rate misdetection was caused by
  G-Sync/VRR (forced via the NVIDIA driver profile for mpv.exe). With VRR
  disabled the rate is detected correctly (240 Hz). With VRR active, fixed-rate
  display-sync assumptions break: wrong rate estimate (video speed errors) and
  occasional mistimed/delayed frames.
- Added VRR/unstable-vsync detection: >= 3 estimator re-measurements within
  3 s log a warning naming VRR and the two remedies (disable VRR for the app,
  or `--d3d12-sync-interval=0`). Both D3D12 and D3D11 contexts.
- Restored `base_vsync` drift smoothing for explicit-0 backends
  (`vsync_drift_smoothing()` in `video/out/vo.c`): commit `bcccdbb918` had
  disabled all of `vsync_skip_detection()` while `skipped_vsyncs == 0`, which
  also disabled the upstream drift correction - a slightly-off assumed
  interval (e.g. 239.76 vs 240.00 Hz) could accumulate into presentation
  phase glitches. The smoothing now runs without counting delayed frames.
- Every mistimed frame now logs its A/V drift / vsync / drop_repeat context
  (`player/video.c`, verbose) so field logs distinguish A/V-drift corrections
  from render/decode stalls.
- Stats overlay now shows the peak GPU pass time (from `vo-passes`) on the
  OSD and in the per-second log line; on the 240 Hz system this directly
  shows whether any pass spikes exceed the ~4.17 ms frame budget.
- Docs: `DOCS/d3d12.md` gained a VRR section (driver profiles can force
  G-Sync without `ALLOW_TEARING`) and a field-diagnosis procedure.
- Validation: `meson test -C build -t 2` 261 OK (3 pre-existing libxml2 shell
  failures); WARP extended acceptance 32/32; native D3D12/D3D11 smoke runs
  measure 143.964/143.966 Hz vs reported 143.963/143.964 Hz with jitter
  0.0000 and no mistimed/unstable warnings.
- Follow-up: run the 8K 60 fps HDR file on the 240 Hz system with the overlay
  + `cplayer=v` log; the mistimed log lines and the GPU peak tell us whether
  corrections come from A/V drift or per-frame spikes. GPU load < 40 % alone
  does not rule out occasional > 4.17 ms pass spikes (P95 is the relevant
  metric, not the average).

## 2026-08-03 — Refresh-rate estimation fixes implemented (all plan phases)

- New shared estimator `video/out/dxgi_vsync.c/h` (mpv + unit tests): seeds
  only from a >= 4-refresh window, EMA within ±10 %, discards + re-measures
  after 12 consecutive out-of-band samples (relock on rate changes /
  locked-in wrong values), rejects seeds at integer multiple/fraction of the
  reported rate up to 3 times (DXGI counter aliasing), treats stale pairs as
  neutral and backwards timelines as -1 (caller resets).
- `video/out/d3d12/context.c`: deadlines are re-anchored to fresh
  `SyncQPCTime + queued * duration` every call (no sequential integrator, no
  synthetic timeline; confirmed delays already show up in the queue depth,
  so the old deadline absorption was dropped). `skipped_vsyncs = -1` while
  the delay detector is unarming, then detector result. Epoch log:
  `D3D12 display sync: measured X Hz (reported Y Hz)`, warn if > 5 % apart.
- `video/out/d3d11/context.c`: same estimator + unarmed `-1` semantics; the
  upstream deadline formula is unchanged.
- `video/out/dxgi_present_sync.{c,h}`: new `mp_dxgi_present_sync_armed()`
  accessor for the unarmed `-1` reporting.
- `video/out/w32_common.c`: `update_display_info()` re-queries the refresh
  rate on every call (HDR/mode switches that skip WM_DISPLAYCHANGE), while
  DPI/color-profile work stays gated on monitor change.
- Diagnostics: `TOOLS/lua/d3d12-stats-overlay.lua` shows/logs
  `nominal/estimated Hz + jitter` once per second; new acceptance case
  `display-fps-override-mismatch` (wrong `--display-fps-override=1000`,
  120 frames, long fixture) post-checks that the estimator's measured rate
  stays within 5 % of the reported rate and the sample-stream estimated rate
  within 15 % (achieved rate can lag the display rate under WARP/occlusion
  load).
- Validation: `meson test -C build -t 2` 261 OK (3 pre-existing libxml2
  shell failures); WARP extended acceptance 32/32 including the new case;
  native hardware smoke tests on the 144 Hz rig: D3D12 measured 143.962 Hz
  and D3D11 measured 143.962 Hz vs reported 143.963/143.964 Hz, no errors.
- Follow-up: re-verify on the 240 Hz HDR system (measured must match
  reported; overlay estimated rate near display rate) and run the full 8K
  AV1 hardware acceptance when the clip is available.

## 2026-08-03 — Refresh-rate estimation frailty analysis (240 Hz HDR report, no code changed)

- User report: on a 4K 240 Hz HDR system (no logs available), display-refresh
  estimation looked wrong and playback ran too fast with
  `display-resample + interpolation`; the 144 Hz rig estimates correctly.
- Analysis (code-verified, see plan in this thread): the D3D12 feedback path
  (`video/out/d3d12/context.c` `get_vsync()`) feeds mpv a *synthetic* deadline
  stream (`last_display_qpc += vsync_duration_qpc`), never re-anchored to fresh
  DXGI stats once running. mpv's rate selection (`check_estimated_display_fps`
  in `video/out/vo.c`) prefers the lowest-jitter estimate, and a synthetic
  stream has ~0 jitter by construction - so any error in `vsync_duration_qpc`
  becomes the permanent playback clock. With interpolation, content speed =
  real_refresh / assumed_refresh, so a 2x-too-large interval estimate (or a
  halved actual rate vs. a locked assumption) runs the video 2x fast.
- Root causes: (1) first `vsync_duration_qpc` sample is seeded unconditionally,
  then the ±1 % acceptance gate rejects every correction - one incoherent DXGI
  `(SyncRefreshCount, SyncQPCTime)` delta pair (documented DXGI quirk: stale /
  incoherent / "unreasonably short" values, cf. Chromium/ANGLE) at startup or
  around an HDR/mode transition locks the wrong rate forever; (2) no coherence
  validation that `elapsed ≈ refreshes * duration`; (3) upstream mpv explicitly
  reverted long-window averaging (`f27767f59e` -> `d3b251bb99`) because
  "values since last disjoint event may include significant error"; our EMA is
  exactly that class of fragile long-window average; (4) `skipped_vsyncs = 0`
  (commit `bcccdbb918`) disables mpv's generic `vsync_skip_detection` for both
  D3D12 and D3D11 even while the detector is unarmed; (5) `last_display_qpc`
  integrator drift causes periodic whole-refresh jumps that silently pollute
  `vsync_samples`; (6) `info->vsync_duration` is never consumed by the core -
  the sample stream is the only rate signal, making the above worse.
- `w32_common.c` nominal path: `display_fps` re-queried only on monitor change
  or `WM_DISPLAYCHANGE`; HDR/mode switches without that message leave a stale
  nominal. QDC path lacks the GDI `/1.001` correction (minor).
- libplacebo fork: no vsync-rate logic; present path is a plain interval
  `Present()`. Recent fork commits (OSD batching, EWA polar, polar split) are
  renderer-side only. Upstream libplacebo has no rate estimation either.
- The fixes from this analysis are now implemented; see the entry above.
  Full plan in this thread.

## 2026-08-03 — Confirmed present-delay feedback (D3D12/D3D11) + dev shell

- Added `video/out/dxgi_present_sync.c/h`: a shared confirmed-delay detector
  for DXGI flip-model swapchains. It reports `skipped_vsyncs` only when the
  present queue grows (submits > displays) and a later sample confirms a
  vblank gap between displayed images (`PresentRefreshCount` delta > expected
  spacing). Startup/seek queue filling, intentional drops, and catch-up
  bursts are suppressed; the detector arms after 8 healthy samples.
- D3D12 (`video/out/d3d12/context.c`): replaced the hardcoded
  `skipped_vsyncs = 0` with the detector and absorbs confirmed gaps into the
  sequential deadline so mpv counts exactly one `vo-delayed` per real delay.
- D3D11 (`video/out/d3d11/context.c`): now reports confirmed skips instead of
  `-1` (generic skip detection), plus guards for incoherent
  `SyncRefreshCount < PresentRefreshCount` snapshots and resets
  `vsync_duration_qpc` on timeline resets.
- Regression tests: `test/dxgi_present_sync.c` covers steady state, confirmed
  delay, intentional drop, recovery without gap, startup suppression,
  interval != 1, and counter reset. `meson test -C build mpv:dxgi-present-sync`
  passes.
- Validation: `meson test -C build -t 2` passes all mpv tests (3 pre-existing
  libxml2 shell failures are environment-only, unrelated); WARP extended
  acceptance passed 31/31 (`build/d3d12-acceptance.json`). Full 8K AV1
  hardware acceptance not run: the test clip is not present on this machine.
- Build env: added `TOOLS/enter-dev-shell.ps1` and documented it in
  `DOCS/release-build.md`. It loads VS 18 x64, prepends LLVM/NASM/cargo/Git
  `usr/bin`, sets the clang-cl/lld-link env vars and
  `MESON_RSP_THRESHOLD=30000`, and validates all required tools. Prevents the
  CMake/MSBuild OBJC hang, missing NASM/cargo/sed failures, and NASM
  response-file breakage during Meson regeneration.

## 2026-08-03 — Initial-start prefill gate (video/audio readiness)

- New `--video-start-prefill=auto|yes|no` (default `auto`) and
  `--video-start-prefill-wait=<seconds>` (default 0.25). On the initial
  restart of a file with display-sync + a VO queue larger than 2 frames, mpv
  now fills the full VO frame queue before presenting the first frame.
- Audio fills while video is still `STATUS_SYNCING` using
  `next_frames[0]->pts` (`get_sync_pts()` in `player/audio.c`), and the first
  frame is presented only after audio is ready. This removes the startup
  `Render queue underrun` and the one-off A/V phase error that previously
  produced a mistimed frame immediately after playback start.
- Regression coverage: interpolation acceptance cases now fail on
  `Render queue underrun` after `starting video playback`; full mode adds a
  `startup` benchmark profile (2 s, warmup 0, user-like EWA/interpolation
  settings) requiring 0 output drops / 0 vo-delayed / 0 mistimed and no
  prefill timeout. `d3d12-benchmark.lua` no longer marks counters invalid
  before the file is loaded.
- Gates: WARP extended 31/31 green; `meson test -C build -t 2` 260/262 OK
  (2 pre-existing libxml2 shell PATH failures).
- Follow-up: the initial A/V lock correction (audio device startup latency)
  is excluded from `mistimed-frame-count` for 250 ms after initial start, so
  the stats overlay reports 0 for the startup phase while later mistimed
  frames are still counted.

## 2026-08-03 — OSD overlay performance: skip unchanged atlas uploads/renders

- mpv `video/out/vo_gpu_next.c`: `osd_entry` now caches
  `change_id`/`format`/`packed_w`/`packed_h`; `update_overlays()` skips
  `pl_tex_recreate` + `pl_tex_upload` for unchanged OSD items (trace
  message: `Skipping unchanged OSD upload ...`). Overlay parts/colors still
  rebuilt per frame.
- mpv `sub/osd_libass.c` + `sub/osd.c`: `osd_object.cache_valid` skips
  `ass_render_frame()` for unchanged OSD/external overlays; invalidated by
  `update_osd`, external add/update/remove, and OSD resolution changes.
  Subtitles unaffected. Bring-up bug fixed: `update_osd()` must clear
  `cache_valid`, otherwise new OSD messages render stale/empty content.
- libplacebo `src/d3d12`: `pl_d3d12_schedule_callback_pending()` defers the
  callback fence to the open command list; `pl_d3d12_tex_upload()` batches
  the copy into the frame submission instead of an eager mid-frame
  `ExecuteCommandLists`. Downloads keep the eager path.
- Gates: WARP extended 31/31 green; `meson test -C build -t 2` 260/262 OK
  (2 pre-existing libxml2 shell PATH failures). Full hardware acceptance not
  run: the 8K AV1 test clip is not present on this machine.
- Deferred: pre-rendering OSD off the VO thread (removes the 1 Hz refresh
  spike on the presentation frame); stable-layout stats overlay.
  See `llm-wiki/osd-overlay-perf.md`.

## 2026-08-03 — Window-resize stalls fixed (EWA polar + DXBC cache + WM coalescing)

- Root cause: D3D12 has no spec constants, so the EWA polar pass baked
  scale/radius/loop bounds into GLSL and recompiled per resize ratio
  (~583 ms SPIR-V + ~876 ms DXBC observed on WARP).
- libplacebo `daf5e42` (mirrored `772fdae0` in
  `%USERPROFILE%\build\libplacebo`): dynamic polar variant with
  runtime UBO bounds on `!array_size_constants` backends, DXBC pl_cache
  keyed by toolchain signature, pass-compile and swapchain-resize timing
  logs. Vulkan specialized path unchanged.
- mpv `aaf7bf201f`: interactive `WM_SIZE` coalesced to one
  `VO_EVENT_RESIZE` on `WM_EXITSIZEMOVE`; programmatic resizes unchanged.
- mpv `bd1880937e`: new `ewa-resize-no-recompile` acceptance case (long
  generated y4m, 45 s Lua watchdog) and harness hardening.
- Harness traps documented in `llm-wiki/renderer-resize.md`: `mpv.com`
  spawns `mpv.exe` (kill tree on timeout, console redirect unreliable),
  `video-pts` removed (use `playback-time`), EOF loop restarts rebuild
  passes, first resize may rebuild the pipeline once (format settle), OSC
  re-layout compiles small OSD passes (non-issue).
- Gates: WARP acceptance 31/31 green in ~1 min; `meson test -C build -t 2`
  260/262 OK (2 pre-existing libxml2 shell PATH failures).

## 2026-08-03 — Wave 2 landed + fully static release

- Wave 2 committed (`ef451d06d6`): srt (libsrt protocol), x265 (encoder),
  qsv via oneVPL (decoders/encoders/filters + vp9_qsv), rubberband AF,
  openal AO. FFmpeg `config.h` now has `CONFIG_LIBSRT/LIBX265/LIBVPL=1`,
  `CONFIG_QSV/QSVENC/QSVDEC/QSVVPP=1`, `CONFIG_VP9_QSV_ENCODER=1`.
- Static Vulkan loader committed (`fd4f8341fe`): patched
  `vulkan-loader/loader/CMakeLists.txt` with a `vulkan-static` target,
  guarded out its `DllMain` (collides with mpv's) and moved the
  mutex/settings init to the once-init path under `VK_LOADER_STATIC`.
  `llvm-readobj --coff-imports build/mpv.exe` lists only Windows system
  DLLs; no vulkan-1.dll, no VCRUNTIME/MSVCP; dist contains only
  mpv.exe/mpv.com + register/unregister bats.
- Gates: release gate `python build-release.py --acceptance` green
  (feature verify + parity allowlist + WARP 30/30 + package). WARP also
  green through `TOOLS/d3d12-acceptance-virtual-desktop.ps1` with
  `--mpv build/mpv.exe` (30/30, all windows moved to the test desktop, no
  DLL errors). `meson test -C build -t 2`: 260/262 OK; the 2 failures are
  pre-existing libxml2 shell tests (Git-bash cannot exec `C:\...\xmllint.exe`
  paths) and are unrelated to the parity work.
- Parity tooling: local component names are now normalized with the same
  alias maps as the reference; `libsrt` protocol alias added; allowlist
  regenerated (qsv, libx265, vp9_qsv and srt closed).
- QSV hwaccels stay a gap: FFmpeg 8.1.2 no longer registers `*_qsv_hwaccel`
  in `hwaccels.h` (reference June 2026 still lists them) - allowlisted.

## 2026-08-03 — Hand-off: parity work mid-flight (Wave 2)

- Session paused mid-Wave-2 with an uncommitted, non-green tree. Full
  hand-off in `HANDOFF.md` (repo root). Committed milestones: Phase 0
  tooling (`8ee3e4d17d`), Phase 1A FFmpeg features (`fef583bbc7`), Wave 1
  deps (`93899d5767`).
- Wave 2 in progress (meson setup green): libvpl (qsv), libsrt, x265,
  rubberband. Blockers found: SVT-AV1 incompatible with clang-cl (EB_NEW
  variadic macro), zimg/libsixel are autotools-only, libarchive/SDL2 hit
  Meson internal-dep probe restrictions, stale Meson option caching.
- User requirements added: fully static release (only mpv.exe/mpv.com, no
  vulkan-1.dll), verify imports with llvm-readobj, and smoke-test mpv.exe
  on Windows virtual desktop 2 at the end.

## 2026-08-03 — Feature-parity baseline vs shinchiro builds

- Compared the local release build against shinchiro release 20260610
  (`mpv-x86_64-20260610-git-304426c`, `ffmpeg-x86_64-git-2576e0943`):
  downloaded the 7z assets, dumped FFmpeg `-buildconf`/feature lists and mpv
  `--*-help`, and diffed against `build/subprojects/ffmpeg/config*.h` +
  `build/config.h`. Raw dumps kept in `build/` only (ignored).
- mpv gaps: angle + dxinterop GPU contexts, openal AO, sixel VO, libarchive
  demuxer, bluray/dvdnav disc, rubberband AF, zimg (fingerprint VF),
  vapoursynth bridge, vavpp; libmpv dev artifact optional. Local extras:
  d3d12 context/API, displayvk, zero-copy d3d12va.
- FFmpeg gaps: all external encoder libs (x264/x265/xvid/svtav1/vpx/webp/
  lame/opus/vorbis/speex), nvdec/nvenc/cuvid, amf, qsv, vaapi, dxva2,
  d3d12va encode, openssl-dependent protocols (rtmpe/ffrtmpcrypt), sftp/srt/
  bluray protocols, libarchive/avisynth/vapoursynth/modplug/openmpt demuxers,
  dash demuxer, ass/drawtext/libplacebo/zscale/rubberband/sofalizer filters,
  dovi_split/ahx_to_mp2 bsfs, openal capture. Root cause: GStreamer Meson
  FFmpeg port has the options but the external libs are disabled/unwrapped;
  mpv release options don't enable the non-D3D12 feature set.
- Plan recorded in `feature-parity.md`: Phase 0 parity tool, Phase 1 FFmpeg
  via Meson port + new wraps (MSYS2 shell only for autotools-only deps; no
  WSL2), Phase 2 mpv options, Phase 3 extended gates. Fallback: official
  FFmpeg configure under MSYS2 consumed via pkg-config.

## 2026-08-03 — FFmpeg pinned to a fixed commit

- FFmpeg now comes from the GStreamer Meson port (`meson-8.1` line) pinned to
  commit `ff59522f2ef9058d67925373982c7b674a0f1fe9` ("Update pass for 8.1.2",
  2026-06-20) instead of the moving `meson-8.1` branch.
- Pin location: default `MPV_FFMPEG_REVISION` + allowlist in
  `build-release.py` and `ci/build-win32.ps1`, plus the release workflow env.
  `subprojects/ffmpeg.wrap` is generated/ignored. Existing local checkouts are
  not refreshed, so this mainly guarantees reproducible fresh clones/CI.
- Bumping FFmpeg is an explicit, validated step: set a new full commit id and
  re-run the release/acceptance gates; branch names (`meson-8.1`, …) are still
  accepted by the allowlist for testing.

## 2026-08-03 — Branch restructure (d3d12 + upstream master)

- mpv repository: `main` renamed to `d3d12` (work/integration branch);
  `master` created from vanilla `mpv-player/mpv` (remote `upstream` added).
  `main` is exactly upstream master + 35 local commits, so rebasing stays
  trivial. Release workflow now triggers on `d3d12`.
- libplacebo: dedicated local repository created at
  `%USERPROFILE%\build\libplacebo` with `master` (vanilla
  `videolan/libplacebo`) and `d3d12` (D3D12 work, rebased onto master). The
  mpv build pin (`libplacebo-d3d12` in `subprojects/libplacebo`) stays until
  the libplacebo repository is pushed to GitHub.
- Published state (same day): `d3d12` and `master` pushed to
  `Oblivionevil/mpvd3d12va`; remote `main` still exists at the same commit.
  **Pending owner action (aufkrawall token has no admin rights):** set the
  mpv repo default branch to `d3d12` (and delete `main` afterwards), create
  private `Oblivionevil/libplacebo`, then push its `master` + `d3d12`
  branches and set `d3d12` as default there.
- Future upstream PRs: mpv PR from this repo's `d3d12`; libplacebo PR from the
  libplacebo repo's `d3d12` — both are clean stacks on top of upstream master.

## 2026-08-03 — Worktree hygiene

- `subprojects/*.wrap` files are now ignored (they are generated by
  `meson wrap` and `ci/build-win32.ps1`); `git status` stays clean after
  builds. Tracked project files are never modified by the build scripts.

## 2026-08-02/03 — First successful Windows x64 release build

- Built `mpv v0.41.0-dev-g00fcc51c1` with `libplacebo v7.372.0` (private `libplacebo-d3d12`
  pinned into `subprojects/libplacebo`) on this machine.
- Toolchain: VS 18 Community + Windows SDK 10.0.26100.0, LLVM 22.1.8 (clang-cl/lld-link/llvm-rc),
  NASM 2.16.03 (local `.tools`), Rust nightly 1.99 (per-user rustup), Meson 1.11.2, Ninja,
  Git for Windows (`sed` for LuaJIT).
- Required local fixes (now in `ci/build-win32.ps1` and `build-release.py`):
  - `OBJC=clang-cl` (Meson CMake probe otherwise hangs/fails with the GNU clang driver).
  - Meson >= 1.11 (1.10 rejects CMake-converted libjxl `static_library(version:, soversion:)`).
  - `SYSTEM_PROCESSOR=AMD64` + quoted variable in Vulkan-Loader `loader/CMakeLists.txt`
    (CMake 4.x aborts on the empty expansion).
  - Uniform `/MT` CRT: `-Db_vscrt=mt` and `MultiThreaded` in all CMake subproject shims
    (libjxl was wrongly `MultiThreadedDLL`; final `lld-link` failed with `failifmismatch
    RuntimeLibrary`).
  - Working `python3.exe` shim in `.tools` (the WindowsApps alias is a dead Store stub).
- Result: fully static `build/mpv.exe` (no VCRUNTIME imports), `build/mpv.com`,
  `build/vulkan-1.dll`, feature-verified (`HAVE_D3D12`, `HAVE_D3D12VA`, `--hwdec=help` lists
  `d3d12va`/`d3d12va-copy`), release zip under `dist/`.
- New `build-release.py` automates toolchain detection, subproject pinning, setup, build,
  verification, WARP acceptance, and packaging.

## RESOLVED — WARP acceptance crash with fail-fast (0xC0000409)

- `TOOLS/d3d12-acceptance.py --mode warp --extended` fails all 30 cases; mpv exits
  `0xC0000409` (STATUS_STACK_BUFFER_OVERRUN / fail-fast) about 0.9 s after startup.
- Reproduces standalone:
  `build/mpv.com --no-config --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12
  --d3d12-sync-interval=1 --d3d12-warp=yes --frames=12 build/d3d12-acceptance-logs/deterministic-420.y4m`
- Log shows libplacebo v7.372.0 initialized, swapchain created
  (`D3D12 swapchain: format R8G8B8A8_UNORM, color space 0`), then
  `Windows HDR auto-detect: ... mode SDR ...` and immediate fail-fast.
- Hypothesis: assertion/abort in the private d3d12 context or libplacebo d3d12 path after
  swapchain/HDR setup (first present/timing?).
- **Actual root cause (2026-08-03):** LuaJIT's Windows SEH error unwinding, not D3D12.
  Vulkan-Loader's CMake INTERFACE target exports `/guard:cf`; Meson's CMake converter
  duplicates it into the final mpv.exe link, enabling Control Flow Guard for the whole
  image. With CFG active, Windows validates longjmp targets and rejects LuaJIT's
  fake-`_JUMP_BUFFER` SEH mechanism (`RtlUnwindEx` -> fail-fast subcode 0x26
  `FAST_FAIL_INVALID_LONGJUMP_TARGET`). Any Lua script error then crashes mpv, even with
  `--vo=null`.
- **Fix:** strip `/guard:cf`, `/guard:ehcont`, `/cetcompat` from the Vulkan-Loader
  CMakeLists in `ci/build-win32.ps1` / `build-release.py` (and quote
  `"${SYSTEM_PROCESSOR}"`). mpv.exe now has no CFG function table; the `err.lua` repro
  exits 0 and the WARP acceptance passes 30/30.

## 2026-08-02 — Sync predictor validated; 65 s hardware run 0/0/0

Migrated from the former `DOCS/LLMWIKI.md` running log (merged 2026-08-03);
the 2026-08-02 entries below are historical records from that date.

- `d3d12-info65.json`: 65 s hardware run on the virtual desktop, 5 s
  warmup, visible stats overlay, RTX 5090, gpu-next, sync interval 1,
  native D3D12VA. Quality profile after warmup: 0 output / 0 vo-delayed /
  0 mistimed; 235.57 Hz measured display rate, vsync ratio 4.0, frame P95
  0.256 of budget, render P95 4.44 ms. The baseline profile (no
  interpolation) had 2 output drops but 0/0 delayed/mistimed -> not counted
  as a full 0-drop acceptance run. A 20 s comparison
  (`d3d12-default20.json`) passed 0/0/0 in both profiles.
- The predictor design is still in the current code (see
  `d3d12-sync.md`): ±1 % duration filter, 7/8 EMA, sequential queue
  deadline, `skipped_vsyncs=0`, late-submission advance.
- Stale claim from the old log: the "250 ms lowpass / 1 s recovery"
  display-resample tuning is NOT in the current code; do not rely on it.

## 2026-08-02 — Virtual desktop wrapper

- `TOOLS/d3d12-acceptance-virtual-desktop.ps1` creates a Windows 11 24H2
  virtual desktop via COM, moves each new mpv test window there, and
  removes the desktop afterwards; the active desktop never switches.
  Supports Windows PowerShell 5.1/.NET Framework (safe per-argument
  quoting, no `ProcessStartInfo.ArgumentList`).
- Full extended matrix on the virtual desktop: 30/30 feature cases with
  the baseline benchmark passed; the 60 s quality benchmark remained open
  at that date (67 output / 90 vo-delayed / 67 mistimed with overlay,
  audio, native D3D12VA).
- Runs never pass `--window-minimized=yes`: minimized windows invalidate
  resize/fullscreen lifecycle coverage.

## 2026-08-02 — D3D12VA feature matrix after revert

- Hardware run (RTX 5090, gpu-next, D3D12, sync interval 1, native
  D3D12VA, overlay): 15/15 function tests passed (scalers, interpolation,
  BT.2390 + peak detection, FP16/10-bit, dither, deband/grain, sigmoid,
  HDR10/scRGB, `vo=gpu` smoke, lifecycle); static zero-copy audit clean
  (no forbidden copies, no `d3d12va-copy` fallback, no assertion, no
  device-removal error).
- WARP CI smoke with the harness-generated input: 15/15.

## 2026-08-02 — VO assertion regression fixed

- A delayed audio-start gate variant reproduced a VC runtime assertion in
  `video/out/vo.c` (`!in->frame_queued`): the VO query can see a waiting
  frame after the player-side readiness check.
- Fix: `get_display_synced_frame_end()` returns `0` (no deadline) when
  `in->frame_queued` is set. Temporary audio gate + debug logic removed.
- Validation with visible overlay, sync interval 1, interpolation, EWA,
  peak detection, tone mapping, native D3D12VA: 5 s and 20 s runs exit 0
  without assertion; the gate-reproduction run was also clean.
- WARP cannot evaluate the 8K AV1 clip: the software decoder produces no
  frames on the Basic Render Driver (no AV1 HW support) -> not counted as
  renderer/sync success.

## 2026-08-02 — Sync/zero-copy measurements and rejected experiments

- Clean 20 s comparison after the assertion fix: 14 output / 24
  vo-delayed / 14 mistimed at 4.181 ms GPU P95; published 60 s run:
  47/75/47 at 5.247 ms P95. The 0/0 criterion was reproducible but not
  met at that date.
- Rejected (measured, then reverted): libplacebo `hold_pending` path
  batching the two D3D12VA plane transitions into one submit (20 s
  9/19/9, 3.873 ms P95, but 60 s 49/78/49); implicit COMMON->shader-read
  promotion with `ALLOW_SIMULTANEOUS_ACCESS` (11/20/11, 4.674 ms P95); VO
  thread priority `ABOVE_NORMAL` and fixed timing offsets (25/35/50 ms).
- Published renderer stays: single DIRECT queue, explicit subresource
  state tracking, existing DXGI feedback; no async compute/copy queue.

## 2026-08-02 — Sync baseline findings and rejected approaches

- DXGI stats at 240 Hz mostly show a stable queue depth of 2 and a
  submission-to-display phase of ~3.8-4.0 ms; single samples occasionally
  report wrong durations (e.g. ~37.7 vs 41.7 kHz QPC ticks) or negative
  future time. Generic VO skip detection counts these as `vo-delayed`; the
  audio controller typically sees +22-30 ms A/V difference and discards up
  to four vsyncs as `mistimed`.
- Rejected: using the A/V filter value directly for drop decisions
  (20 drops / 33 delayed in 20 s); DWMFlush, FLIP_SEQUENTIAL, extra
  present waits, fixed vsync phase, negative timestamp clamping, queue
  caps (worse or not reproducible); a robustness filter for single DXGI
  durations and a slow submission-phase PLL (insufficient improvement).

## 2026-08-02 — Release workflow and milestones

- `.github/workflows/release-on-merge.yml` (verified 2026-08-03): builds
  on `d3d12` pushes, checks out `libplacebo-d3d12` into
  `subprojects/libplacebo` before building, runs meson tests + WARP
  acceptance, and publishes `mpv.exe`/`mpv.com`/bats plus
  `d3d12-acceptance.json` as a pre-release (`--prerelease
  --latest=false`) with tag `v<MPV_VERSION>-merge.<UTC yyyyMMdd>.<12-char
  sha>`. Failed builds create no release; manual `workflow_dispatch`
  re-runs the same pipeline (no build-run-id input), so the tag follows
  the dispatch commit.
- Milestones from the old log: mpv `8570b64500` "d3d12: cover zoomed EWA
  and stabilize overlay startup" (verified in history); libplacebo
  `a838094d67` (large polar downscales split into multiple dispatches) is
  not verifiable in the shallow subproject checkout - unverified.
