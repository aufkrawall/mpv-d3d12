# Changelog

## 0.42.0-d3d12-0.6 (2026-12-30)

### New

- **Reports about displays that don't follow VRR (`--d3d12-vrr-report`):** records the state
  of the system when a display follows with `--d3d12-vrr=auto`, and when it does not. Off
  by default. Before that it needed a special build.

### Fixed

- **Video playing too fast and stuttering with the dynamic refresh rate of Windows 11:**
  Windows reports 60 Hz then, but does not hold presents to that rate, so with display
  sync mpv showed frames at more than twice the speed, and the estimated refresh rate
  rose to anything up to the maximum of the display. Now mpv keeps the reported rate
  itself. With `--d3d12-vrr` it uses the real maximum of the display instead, e.g. 120 Hz
  for a video with 60 fps on a display with 144 Hz.
- **VRR giving up under CPU load and falling back to interpolation
  (`--d3d12-vrr=auto`):** the check whether the display follows compared a short-term
  estimate of the refresh rate to the declared rate. With other programs using the
  processor, presents were not regular enough for that, and VRR stayed off until the
  window lost focus or the display mode changed. Now the vertical blanks of the display
  are measured, and it is only refused if it really stays at the nominal rate. The
  frame statistics of DXGI, which were used before, can stop while a display follows.
  This does not help if Windows or the driver don't let the display follow at all.
  If a refused display turns out to have a variable refresh rate later, VRR is tried
  again.
- **Cut off picture with black bars above or beside it, e.g. in a snapped window
  (libplacebo):** frames that are rendered ahead of time were cut off by the size of the
  bar. With interpolation they were shown like that. Without it they were useless, and
  large textures were allocated again for each frame: after snapping a window several
  times, 3.4 GB of video memory were in use instead of 1.7 GB. New window sizes could
  also stop playback for some 100 ms to compile shaders for the wrong size.
- **VRR staying off after a temporary problem (`--d3d12-vrr=auto`):** a refused display was
  only tried again when the window lost focus or the display mode changed. Now it is
  also tried again after 10 seconds, and then at growing intervals of up to 10 minutes.
- **Refresh rate spikes after a late frame with VRR:** the next frame followed after a
  very short time, so that the refresh rate dropped and then jumped up. The delay is
  now made up for over the next few refreshes, without losing any.
- **Fixed refresh rate mistaken for VRR:** with a declared rate just below the maximum of
  the display (e.g. 47 fps at 144 Hz), a display that did not follow was accepted.
- **Uneven GPU load after a single missed refresh (`vo_gpu_next`, display-sync):** with 2
  refreshes per frame, e.g. 60 fps at 120 Hz, rendering frames ahead of time never caught
  up again until the next seek. From then on a part of each frame was only rendered when
  it was due.
- **Display-sync without frame statistics (D3D12):** if DXGI stopped providing them, each
  frame was treated as a jump in time, so that neither the refresh rate was measured nor
  delays were noticed.
- **High CPU usage if nothing can be shown (`vo_gpu_next`, display-sync):** with a hidden
  window on Wayland, or a D3D12 window that can't be resized, frames were drawn as fast
  as possible.
- **HDR brightness freezing with a busy GPU (libplacebo):** if the GPU was more than one
  frame behind, all measurements were thrown away right before they were complete, and
  tone mapping used an old one until the next seek.
- **Downloads into a destroyed buffer (libplacebo, D3D12):** an asynchronous texture
  download wrote to freed memory if the application destroyed its buffer before that. mpv
  itself does not do this.

### Changed

- **Shipped configuration sets `priority=abovenormal`:** the threads that decode and
  queue frames had to wait up to 6 ms for a processor if all of them were busy, which is
  most of a refresh at 120 Hz. The compiled-in default is still that of vanilla mpv.
- **Release identity:** `MPV_VERSION` and the release tag move to
  `0.42.0-d3d12-0.6`, so released binaries report `v0.42.0-d3d12-0.6` from
  `mpv --version`.

## 0.42.0-d3d12-0.5 (2026-12-27)

### Fixed

- **Late-frame mode triggering falsely and never exiting (`vo_gpu_next`, display-sync):**
  fixed a seconds-vs-nanoseconds unit mismatch when passing `vsync_interval` and
  `ideal_frame_duration` to `mp_late_frames_plan()` that truncated acquire-wait
  limits to 0 ns, falsely entered late mode, dropped frames down to the 100 ms
  cap, and prevented late mode (and interpolation) from ever recovering. Also
  clamped skip rounding against 32-bit `long` overflow and cleared stale
  resolution-dependent GPU cost history and exit backoff on output resize.
- **Interpolation cadence corruption across display-rate switches (VRR
  engage/disengage/retarget):** fixed a seconds-vs-nanoseconds mismatch in
  display-grid retiming that skipped rescaling `ideal_frame_vsync_duration` and
  overwrote `vo_frame.vsync_interval` with nanoseconds.
- **Managed VRR stuck in `Present(1)` cooldowns at moderate GPU load:** split
  ahead-of-time frame preparation (`prepare_frames_ahead()`) to run at most one
  phase (`POST` or `PRE`) per flip whenever each source frame spans at least two
  refreshes (including all `m >= 2` managed-VRR grids), keeping per-flip GPU
  submissions inside one slot while retaining both phases per flip on
  ~1-refresh-per-frame cadences; also fixed fallback `vsync_duration` units when
  the frame-queue mix ratio is unset.
- **Judder after window resize, pause/resume, DXGI discontinuities, and
  out-of-band redraws (D3D12):** reset presentation timing on every actual
  swapchain resize (fixed-rate, synchronized fallback, and managed VRR),
  preserved confirmed VRR locks across same-display resizes, surfaced timing
  discontinuities instead of clearing `expecting_vsync` (which triggered
  out-of-turn mid-playback redraws) or diffing across DXGI `DISJOINT`, error,
  resume, and redraw boundaries, stopped presenting unrendered backbuffers when
  frame acquire or submission fails, and stopped unpaused still redraws from
  stepping the frame queue backwards and flushing the cache/HDR peak state.
- **Pulldown judder when unfocused or after auto-VRR refusal (`--d3d12-vrr=auto`,
  `--d3d12-vrr-focus-only=yes`):** let the focus-loss settling bridge finish
  (with a bounded 3 s timeout) so unfocused playback returns to the physical
  refresh rate, regular interpolation, and late-frame skipping as configured;
  returned to the native physical display grid when no reduced whole-vblank
  divisor fits (e.g. 60 fps on 144 Hz) instead of pacing `Present(1)` off-grid,
  and seeded reduced whole-vblank fallbacks from the settled measured refresh
  rate.

### Changed

- **Release identity:** `MPV_VERSION` and the release tag move to
  `0.42.0-d3d12-0.5`, so released binaries report `v0.42.0-d3d12-0.5` from
  `mpv --version`.

## 0.42.0-d3d12-0.4 (2026-12-25)

### New

- **GPLv3 text in the release archive:** the combined binary is effectively
  GPL-3.0-or-later, but only the GPLv2 and LGPL texts were included. The archive
  now also contains `LICENSE.GPL3`.
- **Simulated display for automated tests** (`--d3d12-test-display`, off by default):
  the release tests no longer depend on the monitor, its VRR state, the graphics
  driver or how busy the machine is.
- **No local paths in releases:** `mpv.exe` and the attached test report contained
  paths of the machine that built them, including the name of its user.

### Improved

- **Live window resizing:** the picture follows the window edge again while it is
  being dragged, with all video outputs. It used to keep its old size until the
  mouse button was released.
- **EWA scaling speed:** with D3D12, D3D11 and OpenGL, the `ewa_*` scalers take
  about a third less GPU time for upscaling, 30 % less for 2160p to 1440p, and half
  for 2160p to 720p. HDR no longer costs extra. Measured on an RTX 5070 with
  `ewa_lanczos` and anti-ringing; the output is slightly more precise than before.
  Resizing the window and adjusting `--scale-antiring` still do not compile new
  shaders.
- **D3D12 command submission:** releasing resources, reading GPU timers, and
  polling already-submitted buffers or textures no longer submits an unrelated
  open command list, and releasing multi-plane hardware video frames now
  batches all plane transitions into a single queue submission. Descriptor
  heaps and upload buffers are reused instead of being created again for each
  frame, and uploads no longer go through a temporary copy in system memory.
- **Frame generation:** skipped unnecessary ahead-of-time post-processing of
  source frames while frame generation is active (synthesized frames only
  consume the pre-stage composites).
- **D3D12 GPU readback:** polling a buffer now also prepares its copy to system
  memory, so reading the HDR peak no longer waits for the current frame.
- **Option changes during playback:** an ICC profile loaded by
  `--icc-profile-auto` is no longer unloaded and reloaded on every option change,
  which had discarded the frame cache and defeated `--interpolation-preserve`.

### Fixed

- **Motion jumping back and forth when the GPU is too slow for the video (D3D12,
  display-sync modes):** frames were rendered ahead and then dropped unseen, several
  at a time, while others appeared far from the time they belonged to. The player
  now shows only frames that the GPU can finish in time, each at the right moment,
  so what remains is ordinary stutter. More frames are shown as well, for example
  39 instead of 23 per second at 60 fps and 24 ms per frame (simulated).
  Interpolation is off meanwhile. Skipped frames count as dropped.
- **Tearing when the GPU is overloaded with managed VRR (`--d3d12-vrr`):** a frame
  that the GPU finished too late was still allowed to tear, and appeared in the
  middle of a refresh. Late frames are now always shown whole, and an overloaded
  GPU no longer makes the player give up on VRR.
- **A/V sync after missed refreshes with D3D12 and VRR off:** the player learned
  about the delay only after the whole queue had been displayed, up to 40 ms later
  at 144 Hz, and then corrected it twice.
- **OSD changes during playback (D3D12, display-sync modes):** they could show the
  previous frame once more between two frames, and delay the next one.
- **Skipped vsyncs with D3D12 and D3D11 (display-sync modes):** if a frame stayed
  on screen for longer than planned, all of its remaining repeats were shown as
  well, so the video fell behind the audio until another frame was dropped. The
  extra time now counts as repeats, and the next frame appears when it is due.
- **HDR brightness of limited range video:** the ahead-of-time HDR peak
  detection measured raw luma values. For HDR10 video, which is almost always
  limited range, a peak of 1000 nits was detected as 656 nits, black bars
  lowered the average, and bright saturated colors were underestimated, so
  highlights clipped. It now decodes the picture like the regular path, stays
  within the active video crop (excluding decoder alignment padding), and falls
  back to the regular pipeline when pre-tone-map user shaders (such as
  `--video-range-conversion`) are active. Highlights look darker than before
  and show more detail.
- **EWA anti-ringing with narrow blur (`--scale-blur`):** lowered blur values
  whose main lobe fell below half a pixel diagonal could produce NaN pixels
  near texel centers on D3D12, D3D11 and OpenGL.
- **Hidden A/V offset after start and seek:** in the display-sync modes, the
  first A/V difference after every start and seek was treated as zero for the
  rest of playback, so audio that started 180 ms off stayed that way while
  `avsync` showed 0. Only the first measurement is ignored now; a remaining
  offset is shown and corrected.
- **Startup warmup with hardware decoding:** shaders were not compiled ahead of
  the first frame for D3D12VA and D3D11VA frames, only for software decoding.
- **`--video-start-prefill-wait`** limited only the wait for audio. It now also
  limits how long playback start waits for the video queue to fill.
- **Video memory after hardware decoding:** with `--hwdec=d3d11va`, the decoder
  surfaces of the last file (about 2 GB for 8K) stayed allocated while a
  software decoded file was playing. A failed plane mapping also leaked a
  texture with D3D11VA and D3D12VA.
- **Rejected HDR output modes:** a format or color space that the display driver
  refuses is no longer requested, and warned about, on every frame.
- **Older D3D12 GPUs:** unused descriptors are now initialized, as resource
  binding tiers 1 and 2 require.
- **Frame generation at uneven ratios:** GPU timing was reset, with a warning, on
  almost every frame at ratios such as 24 to 60 fps, which left the budget
  governor without measurements.
- **Frame generation properties:** `frame-gen-*` are unavailable while frame
  generation is off, as documented, so stats no longer shows a line for it.
- **`--frame-gen-model`, `--frame-gen-ort-runtime`:** paths such as `~~/model.fgm`
  and relative runtime directories work now.
- **Malformed frame generation models** with offsets or dimensions that overflow
  are rejected instead of being read out of bounds. `DirectML.dll` is only loaded
  from the program or system directory.
- **`L` key:** the binary had replaced mpv's binding (toggle infinite looping)
  with cycling `--video-range-conversion`. The cycle moved to the shipped
  `mpv\input.conf`, so release archives behave as before and the built-in
  bindings match mpv again. The 0.42.0-d3d12-0.3 note that no such binding exists
  was wrong, and so was the claim that mpv's mouse wheel seeks by default: it
  already changes the volume.
- **Release tooling:** `TOOLS/publish-release.sh` accepted a failed acceptance
  report as long as a single case had passed. Local packaging included leftover
  files from an earlier build of the same version. AMF headers are checked
  against a fixed SHA-256. `TOOLS/dev-shell.ps1` failed for commands without
  arguments, and `TOOLS/simulate-ci.ps1` did not find NASM in a fresh clone.
- **Unnecessary wakeups:** the player was woken up before the video output could
  accept the next frame, up to two extra times per frame.
- **D3D12 device loss and buffer waits:** waiting on a D3D12 fence after GPU
  removal or TDR no longer busy-loops forever, and writing to a host-mapped
  buffer after referencing it in an open command list now submits and waits
  instead of deadlocking or racing with texture uploads. Texture downloads into
  host-mapped buffers now stage through readback memory as D3D12 requires.
- **HDR10+/Dolby Vision and scRGB swapchain metadata (D3D12):** per-frame
  dynamic HDR metadata no longer triggers DXGI swapchain reconfiguration on
  every frame, HDR metadata is no longer leaked onto SDR BT.2020 outputs, and
  16-bit scRGB HDR outputs now transmit HDR10 metadata as intended.
- **Delayed HDR peak detection and vanilla defaults:** `--allow-delayed-peak-detect=yes`
  now flushes and consumes histograms across pipelined frames instead of
  dropping in-flight buffers, `scene_avg`/`scene_max` are quantized alongside
  `avg_pq_y`/`max_pq_y` to avoid per-frame tone-map LUT churn, and running with
  vanilla `--no-config` defaults (`rise_rate=0`, `fall_rate=0`,
  `scene_cut_spatial=0`) now uses upstream libplacebo's smooth scene-change
  hysteresis.
- **HDMI 2.1 VRR EDID parsing and paused refresh:** fixed a one-byte offset in
  HDMI Forum VSDB (HDMI 2.1) VRR range parsing so the gaming-flags byte is no
  longer misread as the minimum refresh rate. `--d3d12-vrr-pause-refresh=auto` now
  requires an explicit adaptive-sync EDID declaration instead of treating
  fixed-refresh base-block range limits as VRR, and fixed stale VRR fallback
  state when pausing, minimizing, or changing sync interval.
- **D3D11VA zero-copy sync with D3D12:** D3D11 video-processor deinterlacing
  now holds the shared D3D11 device lock across the full Wait/Blt/Signal
  sequence and verifies Wait/Signal HRESULTs (both in `vf_d3d11vpp` and the
  FFmpeg `dxva2.c` patch) before publishing decode-complete fence values;
  D3D11VA teardown drains in-flight D3D12 work before releasing shared surfaces
  and fences.
- **Windows multi-monitor refresh-rate lookup:** failing to query one
  DisplayConfig path's source name no longer aborts the search for later
  monitors.

### Changed

- **Release identity:** `MPV_VERSION` and the release tag move to
  `0.42.0-d3d12-0.4`, so released binaries report `v0.42.0-d3d12-0.4` from
  `mpv --version`.

## 0.42.0-d3d12-0.3 (2026-12-21)

### New

- **`TOOLS/subproject-git.py`:** one place to see and maintain the checkouts
  under `subprojects/`, which are independent repositories the mpv tree ignores.
  `status` prints describe, dirty state, ahead/behind and the effective push
  target per checkout; `fetch [name]` and `update [name]` fetch and fast-forward
  (refusing a dirty tree or a detached HEAD, which is why a blanket `git pull`
  loop is not safe); `guard` and `push` handle local-only edits.
- **Submodules follow their superproject:** updating `libjxl-cmake` left
  `third_party/brotli` and `third_party/sjpeg` on the previous commits, because a
  superproject update does not move submodules. They showed up as modified and,
  worse, the build compiled them at the wrong revision. Both the build refresh
  and `TOOLS/subproject-git.py update` now run `git submodule sync` plus
  `submodule update --init --recursive`, including against an already
  up-to-date checkout, so the drift repairs itself.
- **Subproject editor noise:** `.meson-subproject-wrap-hash.txt` and the other
  artifacts a build leaves inside a checkout no longer show as untracked changes.
  They are excluded per checkout through `.git/info/exclude` (a marked block that
  `guard` maintains), plus one entry in the user's global gitignore for the wrap
  hash file, instead of a `.gitignore` commit inside someone else's repository.
  The duplicated git internals found in `libsixel-cmake` were removed as well;
  that clone had `HEAD`, `config`, `index`, `info/`, `objects/`, `hooks/`,
  `description`, `FETCH_HEAD`, `packed-refs` and `shallow` copied into the work
  tree. Tracked build patches in `ffmpeg`, `rubberband` and the `libjxl`
  submodules stay visible by design.
- **Builds refresh the subprojects:** `build-release.py` now fast-forwards every
  wrap checkout to its upstream branch before configuring Meson, matching what
  CI gets from a fresh clone - previously an existing tree could compile months
  old libass/dav1d/aom while the release note claimed the opposite. Tracked
  modifications or diverged local commits leave a checkout untouched and are
  logged; `--no-refresh-subprojects` restores the previous behavior, and the
  revisions actually used are still recorded in `build-inputs.txt`.
- **Sync and push after a rebase:** the helper's `push` now uses
  `--force-with-lease` against a dedicated `mirror` remote, because a rebase
  rewrites the branch and the mirror's previous tip is no longer an ancestor -
  a plain push is rejected as non-fast-forward, which is what the VS Code push
  button does. `guard` also sets `pull.rebase=true` (the Windows system
  gitconfig defaults to merging). Measured while testing on libass: the rebase
  pull finished without replaying the one local commit, while an explicit
  `git rebase <upstream>` replayed it, so `update <name>` (fast-forward only)
  is the safe way to refresh a checkout that has local commits.
- **Push safety for upstream clones:** `guard` points each subproject's push URL
  at `subprojects/.local-forks/<name>.git`, a local bare mirror created on first
  push and configured to accept shallow pushes. A `.gitignore` commit or a
  mis-clicked VS Code push inside `subprojects/libass` now lands in our mirror
  instead of `github.com/libass/libass`. `libplacebo` is exempt - it is our own
  fork, so pushing there stays normal.

### Fixed

- **Acceptance on VRR-capable hardware:** the shipped `d3d12-vrr=auto` engages
  on any display that states an adaptive-sync range, and while engaged the
  renderer suppresses interpolation by design. The `tscale` mixing cases and
  `display-fps-override-mismatch` therefore could not pass on such a host at
  all, and `d3d12-pause-refresh-cadence` compared its cadence against the
  declared VRR nominal instead of the physical refresh grid; all three now pin
  `--d3d12-vrr=no`, because VRR is not their subject. When the display driver
  refuses to vary the rate entirely (the renderer's own "display did not follow
  the declared ... Hz" revert), `d3d12-vrr-auto-stated-range-gate` is recorded
  as skipped with that reason and the matched log line instead of failing,
  since managed-VRR pacing is unobservable there. A display that does follow
  keeps the normal pass/fail path.
- **Automatic deinterlacer drain state:** `--deinterlace=auto` now preserves its
  recreate/release decision across asynchronous filter drains and counts only
  distinct newly consumed input frames, not held-frame retries after drain or
  backpressure. Reset and non-yes-to-auto mode changes start a fresh hysteresis
  window; yes-to-auto preserves the observed progressive history and releases
  immediately only when the 120-frame threshold was already reached. Real
  filter-runner regressions cover mode/parity drains, 119/120 release, reset,
  backpressure, and flagged re-entry.
- **Fixed hardware surface pools:** decoder-queue reservation now mirrors the
  queue's one-frame minimum and uses checked arithmetic for player hints and
  pool sizes, rejecting overflow, negative shrinkage, and D3D11VA requests above
  64 surfaces instead of allowing wraparound or silent clamping. Native D3D11VA
  now derives its temporal reserve from the driver's actual processor
  capabilities for the current frame size and every selectable mode, with the
  static 16-surface upper bound as a query-failure fallback. Filter insertion
  and removal still avoid decoder reinit, keyframe waits, and packet drops, and
  later mode/scale selections are checked against the recorded reserve so they
  fail loudly rather than exhausting the pool. The H.264/HEVC codec base remains
  17 plus active frame threads. On the RTX 5070's 8K P010 capability set, 2 past
  plus 1 future reference gives a 3-surface reserve: the shipped AV1 example
  needs 33 surfaces instead of 46, avoiding the previous `E_OUTOFMEMORY` while
  retaining forced-deinterlace support. A standalone 30-frame 8K decode matched
  independent software hashes on every frame. Existing D3D12VA sizing is
  unchanged. The 17-versus-16 fallback and 4-versus-3 capability-reserve
  current-frame overlaps still require hardware max-ref proof.
- **D3D11 progressive passthrough:** mode 0, BOB, and BLEND now select zero
  past/future processor views even when every driver processor advertises more
  than eight references, instead of hard-failing a configuration that requested
  no temporal processing. A focused production-selector regression covers the
  all-processors-over-8 case and the temporal fallback boundaries. A driver
  reporting zero rate-conversion capability records now fails with `NO_CAPS`
  instead of falling back to processor 0.
- **D3D11VA interop error paths:** shared-handle HRESULTs are checked, cache
  reference OOM uses the uncached open path, persistent cache errors are
  rate-limited with totals, and only successful opens increment the counter.
  Decode-fence reads use one snapshot and emit D3D12VA-equivalent profiling
  events. Sharing probes now cover actual formats, bind flags, handle creation,
  and D3D12 open with actionable failures. Their 64x64/one-to-two-slice scope is
  explicit: production-size 8K/30-slice allocations, DecoderBeginFrame, and real
  codec submission remain hardware residuals. Probe/map failures stay fatal and
  actionable; no automatic copy fallback was added.

### Improved

- **Acceptance defaults and deinterlace coverage:** the vanilla manifest now
  guards the requested codec/scaling/deinterlace defaults, shipped config keys
  are checked in both directions, and float defaults use print-precision-safe
  relative+absolute comparison. Focused tests cover the 0.981251/0.9813 rounding
  case and reject 0.01 versus 0.0109. A real `mpv.com --list-options` smoke test
  runs when `MPV_BINARY` is supplied and explicitly skips otherwise. Pool tests
  now use release-active `mp_require` assertions rather than compilable-out
  plain `assert`. New user-run cases exercise runtime deinterlace mode/parity
  drains, release at 120, and flagged re-entry.

### Changed

- **Release identity:** `MPV_VERSION` and the release tag move to
  `0.42.0-d3d12-0.3`, so released binaries report `v0.42.0-d3d12-0.3` from
  `mpv --version`. The version string is compiled in from `git describe`, so it
  is only stable-looking when the build runs from the stable tag - the
  `-merge.<date>.<sha>` tags stay per-build snapshots and stay prereleases.
- **Releases are built locally by default:** a tag-triggered Windows release job
  bills roughly two hours of Actions minutes (Windows runners bill double) and
  the account's included minutes kept running out, so
  `.github/workflows/release-on-merge.yml` no longer has a `push` trigger and is
  a hand-dispatched fallback that takes the tag as its only input. The default
  procedure is `python build-release.py --release`, which refuses anything but a
  clean tree whose `HEAD` is tagged `v<MPV_VERSION>` (the check the `preflight`
  job used to do), then builds, runs the Meson tests and the WARP acceptance
  matrix, and writes `dist/mpv-windows-x86_64.zip` plus
  `dist/d3d12-acceptance.json`; `TOOLS/publish-release.sh` publishes exactly the
  assets CI produced, and `BUILD_HOST` names the actual build host in the
  release notes instead of claiming a runner image that never ran the build.
  The notes' acceptance claim now reads the report's `passed` flag rather than
  checking that a file exists, and a report that records failures is refused
  unless `ALLOW_FAILED_ACCEPTANCE=1` is set deliberately.
- **Release workflow hardened:** the tag workflow now denies all permissions at
  the top level and grants `contents: read` to `preflight`/`windows` and
  `contents: write` only to `publish`; every checkout sets
  `persist-credentials: false` (the libplacebo deploy-key checkout was verified
  to keep everything it needs), and `publish` checks out before downloading the
  assets because checkout removes an existing workspace's contents when `.git`
  is absent, which would otherwise delete `dist/`.
  All third-party actions are pinned to full commit SHAs with
  `.github/dependabot.yml` watching for updates, the tag reaches the scripts
  through env instead of source interpolation under one tightened regex, and
  the aged-token explanation is documented as a working theory, not fact.
- **The CI compiler cache can no longer fail silently:** the per-run timestamp
  cache key is replaced by a content/toolchain key (hash of the workflow file,
  `build-release.py` and `rust-toolchain.toml`; `MPV_VERSION` is deliberately
  excluded so a version bump does not force a cold cache) with a restore prefix,
  the cache is saved only on success, the pre-created empty `CCACHE_DIR` is
  gone, and a stats gate fails the job when ccache is missing or reports 0
  cacheable calls after a successful build (a genuinely cold first run still
  reports cacheable calls and correctly stays green). Job-level `CC`/`CXX` are
  plain `clang-cl` because `build-release.py` supplies the absolute ccache path
  itself.
- **`TOOLS/publish-release.sh` converges and stays honest:** notes are written
  to a mktemp file with trap cleanup, the acceptance paragraph is conditional
  on the report actually being attached, an existing release gets its assets
  uploaded first and only then its title and notes updated (drafts published,
  Latest moved last, stable vs `-merge.` distinction kept), so an upload
  failure leaves a draft unpublished and never moves Latest prematurely; a
  `gh release view` failure that is not "release not found" aborts instead of
  risking a duplicate create. The notes state the real maintenance policy
  (pull requests supported, bug reports not processed) instead of claiming a
  staffed issue tracker.
- **The CI simulator no longer drifts from the workflow:** it simulates the
  preflight tag check and lints the workflow file in the fresh clone (publish
  step order, asset layout, packaging file-set parity), and its packaging now
  matches the real file set - `mpv\input.conf` and `build-inputs.txt` are
  copied, and no Vulkan DLL is copied anywhere because the loader is linked
  statically (the workflow's dead glob is removed too).
- **`TOOLS/subproject-git.py` hardened:** an unterminated scratch block in
  `.git/info/exclude` is refused instead of silently dropping the content after
  it, and the refusal is mutation-free in both `guard` and `push` (no mirror,
  remote, config or push-URL changes); exclude writes are atomic (temporary
  sibling + rename) so a crash cannot create the orphan block; a detached-HEAD
  push is refused before `guard` mutates remotes or creates the mirror; `fetch`
  skips the push-only mirror remote; `status` surfaces non-origin push URLs for
  every checkout, labeled own-fork/guarded/unguarded from actual origin state
  (libplacebo's `upstream` included);
  `update` checks the submodule sync/update return codes; shaderc's
  `p.diff.failed` marker is excluded alongside `p.diff`/`p.diff.applied`.
- **Regression tests for the release tooling:** `test/test_release_workflow.py`
  (meson test `release-workflow`) statically guards the workflow, simulator and
  publish-script shapes above, `test/test_subproject_git.py` (meson test
  `subproject-git`) runs the helper against throwaway repositories in a temp
  dir, never the real checkouts, and `test/test_publish_release.py` (meson test
  `publish-release`) runs the publish script under bash against a mocked `gh`,
  proving the upload-before-edit failure order and the view error distinction
  (skips when no bash is available).

- **The compiler cache works, and builds are no longer cold:** `ccache` was
  configured but never used. `build-release.py` passed
  `CC="ccache clang-cl"`, which Meson 1.11.2 accepts and then drops for
  clang-cl, so `build.ninja` called `clang-cl` directly and no cache directory
  was ever created - the CI restore said "Cache not found" on every run and the
  save warned "Path Validation Error ... hence no cache is being saved" while
  the job stayed green. `CC`/`CXX`/`OBJC`/`OBJCXX` now carry the absolute path
  to `ccache.exe`, which does survive into the compile rules (verified by
  configuring the same trivial project both ways, and by a clean rebuild served
  from the cache). The tag workflow lets ccache create `CCACHE_DIR` on first
  use, saves only on success, and fails the job when `ccache --show-stats`
  reports zero cacheable calls after a successful build, so a missing or
  unwired cache cannot stay green. A cold Windows build was the dominant cost
  of a release; with the
  cache in play, repeat builds stop recompiling ~6300 objects. The fourteen
  stale caches left behind by the removed upstream workflows (2.6 GB) were
  deleted so they cannot evict the ccache.
- **Release publishing moved out of the build job:** the tag workflow is now
  `preflight` -> `windows` -> `publish`. `preflight` compares the tag with
  `MPV_VERSION` and fails in seconds, `windows` builds, tests and packages and
  uploads the zip plus the acceptance report as an artifact, and `publish` is a
  short fresh job that creates or updates the release from that artifact. The
  `v0.42.0-d3d12-0.2` build was green after 1 h 37 m and then failed to publish
  with `403 Resource not accessible by integration`, although its own
  `GITHUB_TOKEN Permissions` banner said `Contents: write`: the token that the
  job captured into `env:` at job start is refused once the job has run that
  long. The publish step no longer sits at the end of a two-hour job, and a
  failed publish is a rerun of one short job instead of a full rebuild (the
  artifact is retained 30 days). `concurrency` still serialises per tag, and
  only `-merge.` tags publish as prereleases.
- **`TOOLS/publish-release.sh` publishes from built assets:** the title and
  notes now live in that script alone, and the CI `publish` job calls it, so a
  release published by hand from a run's `release-assets` artifact is identical
  to one published by CI. It creates the release when the tag has none and
  replaces the assets when it does, so it is safe to repeat. This also covers
  the case where CI cannot run at all: the `v0.42.0-d3d12-0.2` publish job was
  refused before it started, because the account's Actions minutes were
  exhausted ("The job was not started because recent account payments have
  failed or your spending limit needs to be increased"), and the release was
  published from the verified artifact instead - `mpv --version` in the shipped
  archive reports `v0.42.0-d3d12-0.2`.
- **Contribution model documented:** `DOCS/contribute.md` (new "Maintenance
  model of this fork" section) and the README now say plainly that pull
  requests are the supported path and that bug reports are not processed by the
  maintainer - a report is context, and the fix is expected as a pull request.
  Feature work is accepted when it is good, explicitly including unfinished
  areas such as `--frame-gen`, with quality (clean, tested, honest about its
  limits) as the bar. The issue templates and the issue chooser carry the same
  expectation, so nobody spends hours on a report that nobody will act on.
- **Release runner and repository settings:** the self-hosted `mpv-d3d12-ci`
  runner registration is gone (deleted 2026-12-20, along with its local
  directory). It carried the `windows-2025-vs2026` label that the tag workflow
  requests, so a queued release build could have landed on the development PC
  whenever it was online - release provenance depended on whether that machine
  was awake. Tag builds run on GitHub-hosted images only; DOCS/release-build.md
  says not to re-register a runner under a requested label.
- **Issue labels, PR template, topics:** the three labels the issue templates
  request (`os:win`, `core:meson`, `meta:feature-request`) now exist, so filed
  issues get labelled instead of silently losing the template's intent. The
  pull-request template points at this repository's `DOCS/contribute.md` and
  states the fork's scope instead of linking upstream mpv's guide.
- **Private vulnerability reporting is gated on publication:** `SECURITY.md`
  points at this repository's advisory flow, but GitHub only offers private
  vulnerability reporting on public repositories - the API returns 404 while
  this repository is private. Enable it in the same step as the visibility
  flip, or the documented path is a dead end.
- **Dependency pinning stated accurately:** `THIRD-PARTY-NOTICES.md` claimed
  `build-release.py` "pins every dependency revision". It does not: FFmpeg
  (commit), Vulkan-Loader (commit), nv-codec-headers, oneVPL, rubberband and
  srt (tags) are pinned, while `libass`, `dav1d`, `aom`, `libjxl`,
  `spirv-cross` follow upstream branches and `libplacebo` follows the fork's
  `d3d12` branch. The notices now say exactly that and point at the revisions
  `mpv --version` reports.
- **Build inputs are recorded and shipped:** `build-release.py` writes
  `build-inputs.txt` and the packaging includes it in the archive. It lists the
  `git describe` name and commit of every subproject checkout plus its origin
  URL - libplacebo included - and of mpv itself. The generated wraps track
  branch heads (`revision = master`/`main`), so before this the release tag did
  not say which libass, dav1d, aom, libjxl, spirv-cross or libplacebo actually
  went into a binary. Takes effect with the next tag; the
  `0.42.0-d3d12-0.2` archive predates it.
- **Remotes:** the `oblivionevil` remotes are gone from the mpv repository and
  the libplacebo checkout. Both pointed at the previous maintainer's
  repositories, so a stray "push to..." could have published there.

### Fixed

- **VRR auto no longer mistakes a mode range for adaptive sync:**
  `--d3d12-vrr=auto` used to engage whenever the EDID stated any numeric
  range, but the parser falls back to the base block's Display Range Limits
  descriptor (tag 0xfd), which fixed-refresh panels carry too - so auto could
  tear-present on a fixed-rate display for up to the three-second
  confirmation window before reverting. The EDID parser now reports where the
  range came from, and auto engages only on a real CTA adaptive-sync vendor
  block (AMD FreeSync / HDMI Forum VRR). A display that states its range only
  in a DisplayID 2.0 Adaptive-Sync block (detected but not parsed) is refused
  with a log line directing to `--d3d12-vrr=yes`, and so is a 0xfd-only
  display. `--d3d12-vrr=yes` and `--d3d12-vrr-pause-refresh` keep using the
  numeric range exactly as before.
- **VRR refusal and retry state is per monitor:** the auto refusal note, the
  failed-confirmation retry block and the acceptance harness now key on the
  monitor identity (carried in the same atomic snapshot as the range and its
  source) instead of the refresh rate alone, so two same-rate monitors no
  longer share a block signature and a refusal on one monitor neither masks
  nor fails an engagement on another. Blocks are kept per monitor for the
  session - an A->B->A monitor oscillation cannot re-open a failed monitor -
  and engagement no longer carries over between monitors: moving to a
  different monitor, even at the same refresh rate, disengages and
  re-verifies. The `d3d12-vrr-auto-stated-range-gate` acceptance case now
  fails when an engagement ends in a confirmation revert instead of
  accepting it as a successful outcome.
- **Template pins override on-disk wrap drift:** the refreshable set unioned
  WRAP_FILES templates with on-disk wrap revisions, so a drifted
  vulkan-loader.wrap (`revision = main` on disk vs the template's SHA pin)
  made the pinned checkout refreshable - re-breaking FFmpeg's
  hwcontext_vulkan.c. Templates are now authoritative; on-disk wraps only
  contribute subprojects with no template, and only real git checkouts (not
  shim directories like x265/) are refreshable.
- **Manifest consumed set corrected:** `record_build_inputs()` classified
  checkouts by branch-following instead of consumption, labeling pinned but
  required checkouts (ffmpeg, vulkan-loader, vpl-cmake) as 'not consumed'.
  Consumption is now derived from root checkout paths in `build.ninja`, with
  nested paths excluded and missing or empty files marked UNVERIFIED.
  `_wrap_file_hashes()` follows wrap-redirect targets (e.g. fontconfig's
  gperf.wrap), and configure-time-only inputs are called out separately.
- **Skip-build repackage no longer overwrites the manifest:** `main()` called
  `record_build_inputs()` unconditionally before warning about
  `--skip-setup`/`--skip-build`, overwriting build-inputs.txt with new
  revisions next to old binaries. The manifest is now preserved (not
  re-recorded) in that mode.
- **Reconfigure compiler warning checks real state:** the warning compared
  env CC against `meson-private/cmd_line.txt`, which records setup options
  and never contains the compiler - it fired on every reconfigure. It now
  reads the actual compiler command from `build.ninja`'s `c_COMPILER` rule
  and warns only on a real launcher mismatch.
- **build-inputs.txt no longer leaks local usernames:**
  `sanitize_remote_url()` preserved absolute local paths
  (`C:/Users/name/...`), publishing the local username in the public
  archive. Absolute local paths are now redacted; the ssh:// docstring
  matches the code (userinfo stripped).
- **FFmpeg stale-checkout recovery is non-destructive:**
  `check_ffmpeg_revision_current()` told users to remove subprojects/ffmpeg
  AND the build directory, conflicting with the never-hand-delete rule. It
  now attempts a safe fetch+checkout on a clean tree and gives accurate
  non-destructive recovery instructions for dirty/diverged cases.
  `ensure_libplacebo()` handles `rev-parse` failures explicitly.
- **Subproject refresh could discard manual edits:** `refresh_subprojects()`
  in `build-release.py` reverted a dirty checkout with a blanket
  `git checkout -- .`, which would have destroyed uncommitted manual changes
  alongside the script's own build-time patches. The revert now verifies that
  every modified file is registered in `SCRIPT_OWNED_PATCHES` and that its
  content is exactly what the registered patch function produces from HEAD;
  anything else refuses the update with a clear file list. Return codes are
  checked and the dirty flag is re-verified after the revert. `libjxl-cmake`
  has no script-owned files inside its checkout and is never auto-reverted.
- **Shaderc patch could stay unapplied after a refresh:** the untracked
  `p.diff.applied` marker survived a refresh that reverted the tracked patch
  edits, and `prepare_subprojects()` skipped reapplication because the marker
  existed - leaving the tree unpatched while the build assumed otherwise. The
  patch decision is now content-driven (the working-tree file is checked on
  every run); the marker only caches an apply *failure* (`p.diff.failed`) so a
  known-bad patch is not retried every build.
- **Refresh coverage derived from the actual wrap graph:** the refreshable set
  was hardcoded to wraps with literal `master`/`main` revisions plus two
  explicit clones, missing consumed branch-following checkouts like `subrandr`
  and `gperf` (the latter via a wrap-redirect chain through fontconfig). The
  set is now derived from all clone sites and the effective on-disk wrap
  graph, treating non-SHA/non-tag revisions as branch-following.
- **`ensure_libplacebo` never merged:** updating an existing libplacebo
  checkout fetched and checked out the branch but never merged, so a behind
  checkout stayed behind silently. It now performs a real `merge --ff-only`
  of `origin/<branch>` with dirty-tree and diverged refusal.
- **Submodule sync failures were ignored:** `sync_submodules()` ran
  `git submodule sync`/`update` with `check=False` and never looked at the
  return codes, so a failed submodule update left stale content that the
  build compiled silently. Failures now abort before Meson setup.
- **Build-inputs manifest could leak credentials:** `record_build_inputs()`
  wrote `remote.origin.url` verbatim into `build-inputs.txt`, which ships in
  the public release archive. URLs with embedded userinfo (HTTPS
  `user:token@host`, SSH `user@host`) and absolute local paths are now
  redacted before recording. The manifest also records effective wrap file
  hashes and distinguishes root-path consumption from checkouts not
  referenced by build.ninja, without presuming configure-time inputs were
  unused.
- **Repackaging paired stale binaries with fresh revisions:** `--skip-setup`
  or `--skip-build` followed by packaging recorded a fresh `build-inputs.txt`
  next to binaries compiled from older sources. The previous manifest is now
  preserved and the script warns loudly instead of re-recording it. Local
  `package()` and CI both omit Vulkan DLLs because the loader is static.
- **ccache path with spaces broke the compiler command:** `CC`/`CXX` were
  built with a bare `" ".join(...)`, so a ccache installed under a spaced
  directory produced a broken command line. They now use
  `subprocess.list2cmdline()`. The Meson clang-cl root-cause comment was
  corrected (the clang-cl compiler classes hardcode an empty launcher list
  rather than merely failing `detect_ccache()`), and an existing configured
  build directory now warns when `--reconfigure` would ignore a changed
  compiler launcher, documenting the one-time manual `meson setup --wipe`.
- **FFmpeg external-sync patch signaled on failed decodes:** the maintained
  d3d11va external-sync patch published `sync_decode_value` and signaled the
  decode fence even when the frame's buffer submission had failed, telling
  the renderer a surface was ready when it was not. The signal is now gated
  on `!result && SUCCEEDED(hr)`. The patch also gains: a decode-fence wait
  before CPU downloads in `d3d11va_transfer_data`, a loud refusal of CPU
  uploads while external sync is active, documented contracts for the
  unsupported legacy `AV_PIX_FMT_D3D11VA_VLD` path and for fence liveness,
  loud failure when a required patch source is missing from an existing
  checkout, and strict-fast-forward recovery or dirty/diverged refusal when
  an allowed `FFMPEG_REVISION` change would silently keep the old commit.

## 0.42.0-d3d12-0.2 (2026-12-20)

### New

- **Zero-copy D3D11VA on the D3D12 renderer:** `--hwdec=d3d11va` now works without any copyback on `--vo=gpu-next --gpu-api=d3d12`. Decoding runs on a native D3D11 device created on the renderer's own adapter, the decode surfaces are created as shared textures (`D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE`, with a create-time probe and legacy fallback) and opened directly on the D3D12 device once per pool surface, and synchronization uses two shared fences with per-frame/per-surface values - the same protocol the zero-copy D3D12VA path uses (`AVD3D12VAFrame.sync_ctx`), implemented for d3d11va via a maintained FFmpeg patch (`prepare_ffmpeg_d3d11va_sync` in `build-release.py`) plus the new interop driver `video/out/d3d12/hwdec_d3d11va.c`. Previously d3d11va on the D3D12 renderer silently fell back to a GPU->CPU download plus re-upload per frame. Opening a shared handle costs ~200 us of synchronous driver time on NVIDIA, so the opened resource is cached per surface instead of per frame. `vf_d3d11vpp` participates in the same fence protocol, so `--deinterlace=auto` hardware deinterlacing of d3d11va frames also stays zero-copy. Requires the same adapter (LUID) for decode and render; WARP and adapter-mismatch configurations keep the previous copy fallback with a log line.

- **Local CI simulator:** `TOOLS/simulate-ci.ps1` replicates the tag release workflow against a fresh clone (build, Windows tests, WARP acceptance, packaging) so a tag can be validated locally before pushing. CI/build session anti-patterns (wiki-first, runner verification via the jobs API, `pwsh` not `powershell`, nasm/ccache on PATH for all sim phases, log-file polling) are now recorded in `AGENTS.md` and the wiki to prevent repeated multi-hour detours.

### Improved

- **The compiled-default gate now covers every fork option:** `VANILLA_DEFAULT_EXPECTED` in `TOOLS/d3d12-acceptance.py` gained the remaining 23 fork-only options (adapter/WARP/feature level, output format and color space, `--d3d12-dxil`, the VRR group, all twelve `frame-gen-*` options and `--video-start-prefill-wait`), so a compiled-default regression in any of them fails acceptance instead of passing unnoticed. The `--list-options` parser also handles the trailing `[file]` marker that path-valued options print.
- **Documented defaults are tested:** the new `test/test_doc_defaults.py` (`meson test doc-defaults`) parses `DOCS/man/options.rst` against the same manifest and fails when a fork option documents a value that is not its compiled default - the drift that had left six man entries stale. It skips entries it cannot parse, but fails if fewer than eight claims are found, so a mass rewording cannot silently turn it into a no-op. Verified both ways: it reports nothing on the corrected page and the six mismatches on the previous one.
- **Harness import hygiene:** the `vanilla_default_errors` docstring is a raw string again, so importing `TOOLS/d3d12-acceptance.py` no longer emits a `SyntaxWarning` on the `mpv\mpv.conf` path (it would surface in the new test's output).

### Fixed

- **`--deinterlace=auto` could not let go of a stream it engaged on:** once the auto-inserted deinterlacer was in the chain, the condition `interlaced || sub.filter` kept it there for the whole format, so a single misflagged frame - or a progressive shot inside an interlaced programme - locked the stream into field-rate output and reference retention until the image format changed. The decision now lives in `filters/deint_auto.c` (`mp_deint_filter_needed()`, covered by the new `test/deinterlace-auto`): insertion is still immediate on the first flagged frame, release happens after 120 consecutive unflagged frames, and a verbose `deinterlace: released after N consecutive progressive frames` line records it. `--deinterlace=yes` stays unconditional and `=no` still never inserts.
- **Purple window flicker with `--hwdec=d3d11va` at 8K:** the interop cached opened decode surfaces per `(texture, array slice)`, but DXGI hands out one shared handle per *resource* - a fixed hardware pool is a single texture array with one slice per surface. Every slice therefore re-opened the whole array on the D3D12 device, and at 8K (30-surface pool = one 2 GB P010 array) `ID3D12Device::OpenSharedHandle` started failing with `E_OUTOFMEMORY` 0.6 s into playback. The mapper then failed every map, `pl_render_image_mix` failed, and `draw_frame` presented the swapchain image cleared to the fork's purple error colour - the whole window, OSD included, flickering between the few still-cached slices and the error colour. The cache is keyed on the texture now: one open per pool resource, verified from the log as `1 shared-handle opens for 1 cached surfaces` instead of `453 opens for 7`.
- **d3d11va interop handle ownership and an uncached-open leak:** the legacy DXGI sharing fallback returned an `IDXGIResource::GetSharedHandle` value that the interop closed with `CloseHandle`, although a legacy shared handle belongs to the resource and must not be closed; the path that opens a surface without a frames context also added a reference that was never released, leaking one `ID3D12Resource` (and therefore the shared allocation) per open. Both are fixed, and the mapper now reports - verbose and rate-limited - when it maps a surface whose decode fence has not been signaled yet, matching the zero-copy D3D12VA mapper, so `--msg-level=all=v` separates "the render queue waits for the decoder" from "the renderer samples a stale surface". A wrapped D3D12 texture that has no shader resource view now fails the binding with an error instead of sampling a stale descriptor slot, and a dropped render pass is logged instead of silently leaving the target untouched.
- **Hardware decoding fell back to software with the decoder queue enabled:** `--vd-queue-enable=yes` (part of the shipped `mpv.conf`) keeps up to `--vd-queue-max-samples` decoded frames alive, and each one pins a surface of a fixed hardware decoder pool. The automatic pool sizing only counted the VO's frame references, so the pool ran out at playback start ("Static surface pool size exceeded"), three decode errors in a row exhausted `--hwdec-software-fallback`, and playback continued on software decoding. `--hwdec-extra-frames=auto` now counts the decoder queue as well; with the shipped configuration a 1080p d3d11va pool grows from 16 to 24 surfaces and stays hardware decoded.
- **Documented defaults checked against the binary:** every fork-only option's documented default was verified against `build/mpv.exe --no-config --list-options` and the stale ones corrected - `video-start-prefill` (`auto` -> `no`), `--video-start-prefill-wait` (0.25 -> 0), `perfprofiling` (`yes` -> `no`), `--hdr-peak-rise-rate`/`-fall-rate` (25/10 -> 0/0), `--hdr-scene-cut-spatial` (0.35 -> 0) and `--frame-gen-backend`, which now names its `shader` default. The shipped `mpv.conf` values those replace are documented separately, in `DOCS/d3d12.md`'s "Shipped defaults" list.
- **`--d3d12-dxil` was documented as a working path:** the SM 6.0/DXIL shader path is not implemented in this tree (`pl_d3d12_pass_create` fails with an explicit error instead of silently compiling DXBC), so the option is now documented as a reserved flag that only reproduces the rejected benchmarking comparison, and the README no longer lists it as an improvement.
- **Undocumented fork interfaces:** the five `frame-gen-*` properties and `display-vrr-active` are now documented in `DOCS/man/input.rst`, and `DOCS/interface-changes/d3d12-backend.txt` lists every option and property the fork adds instead of only the first D3D12 batch.

### Changed

- **Release identity:** `MPV_VERSION` and the release tag move to `0.42.0-d3d12-0.2`, so released binaries report `v0.42.0-d3d12-0.2` from `mpv --version` (the version comes from `git describe`, so it only becomes a stable-looking identifier when the build runs from a stable tag). The `v0.42.0-d3d12-0.1-merge.<date>.<sha>` tags remain per-push snapshots and stay prereleases; a snapshot release is not retitled into a stable one, because the assets would still self-report the snapshot tag.
- **Public-release documentation and reporting:** `README.md` gained a Download section (what the zip contains, how to start it, requirements, unsigned-binary warning), a Validation status section that separates what CI and the unit tests cover from what is still pending hardware validation (pause refresh, hardware deinterlacing, zero-copy d3d11va interop, HDR peak limits, `perfprofiling`), fork-specific bug-reporting guidance, and the real branch base - `d3d12` sits on mpv master `3138fc8eea` (2026-11-03) with a rebase pending, instead of the previous claim that it is already rebased onto current master. The "complete delta" claim no longer hides the `--frame-gen` option family, and the CI description now says GitHub-hosted runner images instead of self-hosted ones (the label `windows-2025-vs2026` resolves to `GitHub Actions`, verified through the workflow run's job record).
- **Fork-specific security and issue routing:** `SECURITY.md` now reports through this repository's private vulnerability reporting instead of upstream mpv's security team, states that the fork's own FFmpeg/libplacebo patches belong here, and points upstream-only defects at the corresponding projects. The issue templates drop the Linux, macOS and other-platform bug reports - this fork only changes the Windows D3D12 path - and the remaining ones, plus `config.yml`, link this fork's releases and options documentation instead of upstream mpv's nightly artifacts, installation page and Discussions.
- **Release notes in the tag workflow:** the generated release body is no longer four lines of build metadata. It states the verified test coverage, how to run the archive, what the shipped `mpv\mpv.conf` and `mpv\input.conf` do, the requirements, that the binary is unsigned, and where changes, pending validation and bug reports live.
- **Shipped `mpv.conf` HDR comment:** the `allow-delayed-peak-detect` note claimed a synchronous peak readback that blocks the present path for 13-19 ms per 8K frame and called it a tracked open issue. That described the removed pre-deband design: the histogram is recorded in PRE and consumed by POST through a non-blocking poll, and the option only controls whether the tone map shares a dispatch with the histogram. The value stays `no`, for the real reason - allowing the delayed path dropped unread histograms and left a stale peak across transitions.
- **Shipped mouse-wheel bindings:** release archives now carry `etc/input-d3d12.conf` as `mpv\input.conf`, in the same lowest-priority config layer as `mpv\mpv.conf`. It binds `WHEEL_UP`/`WHEEL_DOWN` to `add volume +2/-2` instead of mpv's built-in wheel seeking - the convention of VLC and MPC-HC, the Windows players most users come from, and the alternative mpv's own `etc/input.conf` documents. mpv's built-in wheel-seek bindings stay loaded but are shadowed; a user `input.conf` in `%APPDATA%\mpv` overrides the shipped one and removing the file restores the built-ins. The new `test/test_shipped_input.py` (`meson test input-conf`) pins the binding set and rejects bindings the archive cannot satisfy (scripts, `~~/` paths, shader hooks). Packaging updated in `build-release.py` and the tag release workflow.

- **The `Shift+L` claim was false:** `etc/mpv-d3d12.conf` and `llm-wiki/display-color.md` stated that the fork binds Shift+L to cycle `--video-range-conversion`, but no such binding exists in the binary - the only occurrence is a commented example line in `etc/input.conf`, which the archive does not ship. Both now present cycling as an `input.conf` binding (with the exact recipe) rather than built-in behavior.

- **Subtitle font provider documented:** libass in this build is DirectWrite plus a GDI fallback and **without fontconfig** (HarfBuzz, FriBidi and libunibreak are mandatory libass dependencies and are linked, so shaping, bidi and line breaking are complete). `DOCS/d3d12.md` and the README now record that `mpv\fonts\`, `--sub-fonts-dir` and `mpv\subfont.ttf` work through libass itself, that a `fonts.conf` has no effect in this build, and that `--sub-font-provider=fontconfig` cannot be satisfied.

- **Managed VRR `auto` no longer tear-presents on a display that states no VRR range:** `--d3d12-vrr=auto` used to engage on any `ALLOW_TEARING`-capable swapchain and let the three-second verification fall back if the panel did not follow - which on a fixed-refresh display is up to three seconds of real tearing, once per display/focus signature. `auto` now requires the display to state a variable-refresh range in its EDID (`mp_d3d12_vrr_target()` in `video/out/d3d12/vrr.c`), the only pre-present evidence that a variable rate is a supported mode for that display. Displays that follow a variable rate but forward no EDID range keep working with the explicit `--d3d12-vrr=yes`, and the refusal is logged once (`D3D12 VRR: auto not engaging ...`). The shipped configuration (`d3d12-vrr=auto`) therefore now stays on the synchronized grid on most fixed-refresh monitors instead of showing a tearing burst first.

- **`swapchain-depth=6` is now documented as what it is:** the comment above the shipped value still described a depth-2 swapchain (2 buffers, latency 1) although the option has meant 7 back buffers with up to 6 queued frames since the value was raised - `buffer_count = swapchain-depth + 1` and `max_frame_latency = swapchain-depth` in `video/out/d3d12/context.c`. The comment now states the derived buffer/latency numbers, keeps the depth-2 verification as the documented lower bound, and names the cost (one back buffer per step, up to 6 frames of present-queue slack, about 100 ms at 60 Hz). The stale `#d3d11va-zero-copy=yes` hint is gone: that option only exists for `--gpu-api=d3d11`, and zero-copy d3d11va on the D3D12 renderer goes through the shared-texture interop instead.

- **Interlaced video is deinterlaced by default:** the shipped `etc/mpv-d3d12.conf` now sets `deinterlace=auto`, so decoder-flagged interlaced sources are deinterlaced by the GPU - temporal D3D12 CUSTOM when the exact format/color tuple is supported, otherwise GPU BWDIF - at field rate (25i -> 50p, 30000/1001 -> 60000/1001), while progressive and unflagged frames pass through unchanged and decoded pixels stay on the D3D12 device. The compiled-in default stays `deinterlace=no`, so `--no-config` runs and a user config that sets `deinterlace=no` behave as before; the acceptance manifest guards the shipped value now.

- **Shipped `mpv.conf` drops lines that only restated something else:** `gpu-context=d3d12` and `video-range-conversion=no` are commented out - the first is made redundant by `gpu-api=d3d12`, which makes the explicit-only D3D12 context probe-able while leaving it the only eligible context (no silent fallback to another API), and the second was already the compiled-in default - and the commented Vulkan/d3d11 experiment lines (`vulkan-queue-count`, `vulkan-async-compute`, `vulkan-async-transfer`, `d3d11-exclusive-fs`, `gpu-context=win`) are gone. Shipped behavior is unchanged; the one visible difference is that the D3D12 context now initializes as a probe, which downgrades libplacebo errors and warnings raised during its init to info level. The acceptance manifest dropped both entries in sync.

- **hwdec autoprobe order on the D3D12 renderer:** `d3d12va` is now listed ahead of `d3d11va` in the `--hwdec=auto` probe order. Both initialize zero-copy on the D3D12 renderer now (previously d3d11va could not initialize there at all and auto fell through to the copy variants), so the order decides which one auto picks; explicit `--hwdec=` values are unaffected. `--hwdec-interop=d3d11va` also loads the matching interop driver on both the D3D11 and D3D12 renderers now (previously only the first same-named driver was tried).

- **Fork feature inventory:** the README now enumerates the complete improvement set of both forks instead of a short prose summary - the mpv `d3d12` branch (D3D12 output with Windows HDR auto-detection, zero-copy D3D12VA, managed VRR and pause refresh, `d3d12vpp` deinterlacing, HDR/color pipeline, DXGI pacing fixes shared with `d3d11`, `perfprofiling`, properties/overlay rows, build/test/release tooling) and the libplacebo `d3d12` branch (D3D12 backend and swapchain, split render prepare, peak-detection rework, polar/EWA fixes, tests) - with the fork-only options, their compiled-vs-shipped defaults, and the documented limitations called out; every option name was verified against the built binary's `--list-options` output.
- **Frame generation is not advertised:** the README no longer lists `--frame-gen` (nor the `pl_synth_*` API, its properties or its tooling) while the feature is still being worked on. The options and properties remain documented in `DOCS/man/options.rst` and `DOCS/man/input.rst` because the binary exposes them, and the reference material in `DOCS/d3d12.md` stays accurate; this is a change of what the project claims as a feature, not a removal.
- **Shipped config layout and defaults:** release archives now ship the configuration as `mpv\mpv.conf` (an `mpv` subfolder next to mpv.exe - vanilla mpv's lowest-priority Windows "global" config layer, still auto-loaded, below the user config) instead of `mpv.conf` at the archive root; the shipped defaults change to `dither-depth=auto` and `d3d12-vrr=auto` (compiled-in defaults untouched, acceptance manifest updated in sync). Packaging updated in the tag workflow, `build-release.py` (zip now recurses into subfolders), and `TOOLS/simulate-ci.ps1`.

## 0.42.0-d3d12-0.1 (2026-12-17)

### New

- **Developer tooling and agent instructions:** integrated the standardized baseline from `llm-prompt-templates`, including `TOOLS/discover-debug-tools.ps1`, `tool-paths.example.env`, and guidelines for changelogs, secret leak prevention, and security debugging.

### Improved

- **FFmpeg 9.0.2 upgrade:** upgraded the GStreamer Meson FFmpeg port from 8.1.2 to 9.0.2 (commit `7cb5051831` on `meson-9.0`), bumped AMF headers to 1.5.3 to satisfy the updated AMF version requirement, and verified all native D3D12VA hardware decoding and filtering paths.
- **Upstream synchronization:** rebased the `d3d12` integration branches for mpv and libplacebo onto latest upstream `master` (`mpv-player/mpv` at `3138fc8eea` and `videolan/libplacebo` at `63fdd7db4d`), adapting `vo_gpu_next` and tests to updated libplacebo frame mix APIs while keeping native D3D12/D3D12VA as default.

### Fixed

- **HDR downscaling artifacts:** corrected EWA/Jinc anti-ringing for linear HDR and signed RGB, preventing false fine detail, brightness bias and non-finite pixels without CPU image processing or reducing precision. Normalized SDR retains the existing anti-ringing behavior.

- **D3D12VA MPEG-2 playback:** fixed block corruption in open-GOP videos by preserving the preceding reference picture while decoding I-pictures.
- **D3D12VA AV1 on AMD GPUs:** fixed corrupted pictures and the fallback to software decoding after a few hundred frames on drivers that require reference-only decode allocations (e.g. Radeon RX 9070 XT), by backporting FFmpeg's reference-only slot fix.
- **Windows release build:** fixed parallel builds aborting with `OSError: [Errno 22]` while generating AOM's RTCD headers; AOM sources now always compile after the headers they include.
- **CI Vulkan-Loader pin:** the `vulkan-loader` wrap in `build-release.py` now pins the verified local commit `0683024` instead of tracking `main`; current `main` installs Vulkan-Headers v1.4.372 via its `known_good.json`, which removed `VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME` and broke FFmpeg's `hwcontext_vulkan.c` compile in CI, while local builds keep working on the pinned Vulkan-Headers v1.4.358.

### Changed

- **Stable release engineering:** the tag workflow `windows-release-on-tag` now checks out `aufkrawall/libplacebo` through a read-only deploy key (Actions secret `LIBPLACEBO_DEPLOY_KEY`, only needed while that repository is private), redirects git `--global` writes into runner-local config, and treats only `-merge.` CI tags as prereleases so stable series tags (e.g. `v0.42.0-d3d12-0.1`) publish as full "latest" releases; tag builds run on GitHub-hosted runner images (label `windows-2025-vs2026`; a self-hosted `mpv-d3d12-ci` runner is registered with the same label as a fallback).
- **CI toolchain pin:** the tag workflow now installs `LLVM.LLVM` 22.1.8 and Meson 1.11.2 (matching the verified local toolchain) and prepends LLVM to `PATH`; the runner image's older clang-cl fails the VS 18 STL compiler-version check (STL1000) in CMake subproject try_compiles (libjxl FindAtomics), and Meson 1.12's `/clang:-std=c++11` mapping for clang-cl breaks the VS 18 STL in C++11 mode (harfbuzz). The `aom-cmake` wrap also gained `method = cmake` for Meson 1.12's post-download root-file validation.
- **Repository home:** moved the canonical homes of both projects from `Oblivionevil/mpvd3d12va` and `Oblivionevil/libplacebo` to `aufkrawall/mpv-d3d12` and `aufkrawall/libplacebo`; repointed the build script's default libplacebo pin, the release workflow checkout, and docs/wiki references accordingly.
- **Publishing hygiene:** redacted local user-name paths in `AGENTS.md` and `llm-wiki/debug-tools.md` (placeholders, relative links) ahead of publishing; the fork history was then rewritten with git filter-repo (2026-12-17: repo-root paths -> %REPO_ROOT%, other user paths -> %USERPROFILE%, personal folder layout stripped, absolute file:/// links -> relative, tracked TOOLS/fg bytecode purged, upstream SHAs preserved), so no local usernames or machine paths remain in any pushed ref.
- **Vanilla hardcoded defaults:** compiled-in option defaults now match vanilla mpv `master` (vo selection, video-sync, swapchain-depth, hwdec, scalers, deband/dither, interpolation, HDR peak handling, ICC auto-profile, decoder queue); fork-only options (perfprofiling, video-start-prefill, HDR peak rate limits) default to neutral/off, matching vanilla behavior.
- **Shipped mpv.conf and license texts:** release archives now include the customized D3D12 configuration as `mpv.conf` next to mpv.exe (single source: `etc/mpv-d3d12.conf`, which gains `gpu-context=d3d12` and `video-start-prefill=auto`), plus `LICENSE.GPL`, `LICENSE.LGPL` and `THIRD-PARTY-NOTICES.md`; with no config file present the binary behaves like vanilla mpv, and a user config in `%APPDATA%` still overrides the shipped one.
- **Version identifier:** `MPV_VERSION` now reads `0.42.0-d3d12-0.1` (was `0.42.0-UNKNOWN`) so public builds report an identifiable fork version, matching the `v0.42.0-d3d12-0.1` release tag.
- **Profiling opt-in:** the shipped `etc/mpv-d3d12.conf` now sets `perfprofiling=no` (the compiled default was already off); per-frame profiling folders next to the binary are only written when explicitly enabled.
- **Publishing hygiene (2):** untracked the remaining generated `TOOLS/fg/__pycache__` bytecode (missed by the earlier untrack commit; the files embed local absolute source paths) and neutralized the machine-specific cdb symbol path in `AGENTS.md` and `llm-wiki/debug-tools.md` with a `%REPO_ROOT%` placeholder.
- **Hand-off doc:** moved the frame-generation hand-off from repo-root `HANDOFF.md` to `llm-wiki/log/fg-handoff.md` (kept public, indexed in `llm-wiki/index.md`).
- **Developer tooling sync:** borrowed generic shell-discipline and debug-tool rules from the public `aufkrawall/llm-prompt-templates` baseline (`AGENTS.md`, `llm-wiki/debug-tools.md`), added `TOOLS/tests/test-debug-tool-discovery.ps1`, fixed a corrupted template path reference in `llm-wiki/debug-tools-security-audit.md`, and linked the public template repo there.
- **Repo recreate & rename:** both GitHub repos were deleted and recreated as standalone (non-fork) repositories to drop the GitHub fork link to Oblivionevil — mpv as `aufkrawall/mpv-d3d12` (renamed from `mpvd3d12va`), libplacebo as `aufkrawall/libplacebo`; all branches, settings, topics, and collaborator access restored, local checkouts repointed.
- **Binary purge:** removed the tracked RIFE model binaries (`rife425.fgm`, `rife425.safetensors`, ~43 MiB) and early `fx512*.bin` fixtures (~18 MiB) from all history via a bounded filter-repo pass; model files are now untracked local downloads (`.gitignore`), with source and MIT attribution in `THIRD-PARTY-NOTICES.md`.
