# Performance profiling (`perfprofiling`)

## Summary

`--perfprofiling` (compiled default `no`; shipped `etc/mpv-d3d12.conf` also sets `no`)
writes per-frame timing, present/sync/vsync data and events into
`perfprofiling/<YYYY-MM-DD_HH-MM-SS>/` next to the mpv binary (`frames.tsv`,
`events.jsonl`, `summary.txt`). It exists to explain any dropped, delayed or
mistimed frame from a single session folder without needing the mpv log.
Enable with `perfprofiling=yes` in mpv.conf or `--perfprofiling=yes`.

## Architecture (verified 2026-08-03 against `video/out/perfprofiling.c`)

- Lazy init: `perfprofiling_init()` is called from `run_reconfig()` (VO
  thread) and no-ops unless `vo->opts->perfprofiling` is set. Probing VOs and
  `--perfprofiling=no` never create a folder.
- `vo->perfprofiling` is `_Atomic(struct perfprofiling *)` and must be read
  through `perfprofiling_get()` (acquire) and written with a release store.
  The VO thread publishes it, but the *player* thread reads it too
  (`vo_increment_drop_count`, the mistimed-frame report in
  `player/video.c`), so a plain pointer was a data race. The store happens
  only after the writer thread is running and every field is initialized, so
  a non-NULL result is always fully constructed.
- Producer/writer split: VO thread and player thread only `memcpy` fixed-size
  binary records (FRAME/DXGI/EVENT/QUEUE, 256 B slots) into a lock-protected
  16384-slot ring; a dedicated writer thread (below-normal priority on
  Windows via `SetThreadPriority`) swaps the ring buffers under the lock and
  does all formatting, aggregation and file I/O outside the lock. A full ring
  drops and counts records (`ring-overflow` event) instead of blocking.
  Invariant: profiling cannot stall the VO thread and changes no timing
  behavior (no sleeps/waits/polls in the hot path).
- Output dir is `<exe dir>/perfprofiling/<ts>/` (unique suffix `-N` on
  same-second collisions); fallback to cwd; failures disable profiling with a
  warning. Files are flushed at most every 250 ms (crash loses < 250 ms) and
  finalized on VO destroy.

## Record sources

- `vo.c` `render_frame()`: frame begin (pts, num_vsyncs, offsets, flags),
  where `pts` is `vo_frame.pts` - the frame's **scheduled display time** in
  the `mp_time` base (`player/video.c` sets it to `mp_time_ns() + time_frame`),
  *not* the source PTS. So `pts_s` steps by `num_vsyncs * vsync`, and a run of
  large steps means frames are being repeated, not that frames were dropped.
  draw/wait/flip phases around `draw_frame`/`wait_until`/`flip_page`,
  post-swap vsync state (`prev_vsync`, `base_vsync`, estimated interval and
  jitter, drop/delayed counters). Drop path records a DROPPED-flag frame.
  `do_redraw()` records redraw frames. `vo_queue_frame()` records the
  player-side hand-off (queue_age).
- D3D12/D3D11 contexts (`get_vsync`): DXGI frame statistics snapshot
  (`pp_dxgi_sample`): SyncQPCTime/refresh counters, submit QPC, measured and
  nominal QPC durations, skipped vsyncs, estimator state, relocks. Reset
  branches sample with `est == -1`.
- `player/video.c`: mistimed-frame events (av_diff, vsync, num_vsyncs,
  drop_repeat). `vo_increment_drop_count()`: player-side drop-skip events.
- `vo_gpu_next.c` `draw_frame()`: draw-phase breakdown `acq_us` (swapchain
  buffer acquire / `pl_swapchain_start_frame`), `osd_us` (OSD overlay
  update), `rnd_us` (`pl_render_image_mix`), recorded into the frame record
  by `perfprofiling_frame_phases()`. Attributes long draws to display-paced
  acquire waits vs. GPU render work vs. OSD re-uploads; drivers that do not
  report phases leave them 0.
- The libplacebo frame-synthesis outcome callback records every RIFE/blend
  result, including cached whole-vsync repeats and intentional real-frame
  passthroughs. `fg_us` is the most recently retired synthesis timer sample
  (one blend dispatch or one aggregate RIFE graph); it is deliberately delayed
  and unpaired rather than blocking the VO thread.
- d3d12va hwdec mapper (`video/out/d3d12/hwdec_d3d12va.c`): `decode-behind`
  events when a frame's decode fence is not signaled at map time (rate
  limited to 1/s) - the signature of just-in-time decode stalling the
  render queue.
- D3D12 context resize handling: `swapchain-resize` records requested and
  actual backbuffer geometry, elapsed time, a failed postcondition, and
  recovery after a frame-boundary retry.
- `vo_gpu_next.c` `plan_frame()`: `late-frames` (`start`/`end`) while the GPU is too
  slow for the video, see "Late mode" in [d3d12-sync](d3d12-sync.md). Each frame is
  drawn at most once meanwhile, so per-vsync columns have gaps.
- Derived events (writer thread): vo drop/delayed counter deltas, DXGI
  confirmed present delays, DXGI vsync resets (rate-limited to 1/s).

## `frames.tsv` / `events.jsonl` / `summary.txt`

- Columns documented in `DOCS/d3d12.md`; times are µs, `time_s` is
  session-relative. `dx_phase_us` = `(submit_qpc - sync_qpc_time) mod
  measured_duration_qpc` converted with the QPC frequency (NOT with the
  vsync duration - the first implementation had this wrong and showed
  phases of 100-900 ms).
- Formatter invariant (verified 2026-08-29): the header has 50 fields; the
  base writer emits 39 and the optional DXGI tail adds 11. A missing `%lld`
  for `skipped_vsyncs` temporarily shifted the following varargs, producing
  38-field rows without DXGI / 49-field rows with DXGI and undefined
  int-vs-double formatting. It is fixed in `perfprofiling_writer.c`. Treat
  fields after `vsync_dur_us` as corrupt in the affected
  `2026-08-29_02-30-41` capture; summary counters and earlier timing fields
  remain usable.
- Frame-generation columns are `fg_us`, `fg_ratio`, `fg_k`, `fg_synth`,
  `fg_repeat`, `fg_passthrough`, `fg_cut`, `fg_fallback`, and `fg_tier`.
  Tier 1 is blend; 2/3/4 are RIFE at flow divisor 1/2/4. `fg_cut` is reserved
  (zero) until GPU scene-cut selection lands.
- Flip breakdown (added 2026-08-29): `submit_us` (`pl_swapchain_submit_frame`),
  `swap_us` (the swapchain's `swap_buffers`, itself split into `pace_us` = the
  VRR present-pacing wait and `present_us` = the `Present()` call) and
  `prep_us` (`prepare_frames_ahead`, the ahead-of-time POST/PRE passes; PRE
  also records the early peak histogram using the same source acquire).
  `flip_us` is their sum plus hook overhead. This exists because a flip that
  blows past its budget has three completely different causes - pacing (which
  is a *deliberate* wait and healthy), a present blocked behind a full flip
  queue, and a submission blocked on a command allocator the GPU still owns -
  and `flip_us` alone cannot tell them apart.
- hwdec readiness (added 2026-08-29): `dec_behind` is the largest decode-fence
  deficit seen while mapping surfaces for this frame (0 = decode already
  complete) and `dec_late_maps` counts the maps that had to insert a GPU wait.
  A non-zero value means the decoder is not running ahead: the wait goes into
  the DIRECT queue, so everything submitted behind it - including the present
  - waits for the decoder. Both the draw phase and the ahead-of-time prepare
  report here (attribute with `rnd_us` vs `prep_us`). The `decode-behind`
  event is rate-limited to 1/s and therefore says nothing about frequency;
  these columns do.
- `summary.txt` aggregates min/avg/max/p95/stddev (0.25 ms-bin histograms),
  measured vs nominal Hz, submission phase, and a top-16 total_us histogram.
- `lqdt_lead_us` is relative to the last *queued* frame's predicted display
  time, so with interpolation/queue depth it can be several vsyncs (e.g.
  ~20 ms at 144 Hz); `est_interval_us` is the actual vsync estimate.

## Diagnostics flow

1. `events.jsonl`: every drop/delay/mistime carries the frame's draw/wait/flip
   times; `dxgi-vsync-reset` -> mode change/unstable display path,
   `vrr-warning` -> G-Sync/FreeSync/VRR, `fps-change` -> mode switches.
   `decode-behind` -> hwdec decode fence not ready at map time (renderer
   stall; enable the decoder queue), `swapchain-resize` -> verify the HWND
   client transition reached the requested backbuffer dimensions.
2. `summary.txt`: `total_us` p95 vs frame budget (`1e6/Hz`), `flip_us` p95
   and its `flip:submit` / `flip:swap` (`swap:pace`, `swap:present`) /
   `flip:prepare` breakdown, `queue_age` (player hand-off latency),
   `measured_hz` vs `nominal_hz`, phase histogram, and the "hwdec maps before
   decode done" line. Under managed VRR a healthy flip is almost entirely
   `swap:pace` - that is the deliberate wait for the declared slot. Cost
   showing up in `flip:submit` or `flip:prepare` instead means the render
   queue is stalled, and the hwdec line says whether the decoder is why.
3. `frames.tsv`: filter rows where `drop_total`/`delayed_total` advance;
   `draw_us`/`flip_us`/`lqdt_lead_us`/`dx_phase_us` separate GPU overload
   from late submission and player-side stalls.

## Open questions / stale-risk

- General renderer-pass GPU timers are still absent. RIFE is the exception:
  its governor already needs non-blocking aggregate pass timers, so
  perfprofiling exports the delayed observations without trying to pair them
  with the current frame.
- Runtime toggling of `perfprofiling` (via property set) is not supported;
  the option is read once at first reconfig.
- The virtual-desktop wrapper's teardown check ("Active virtual desktop
  changed unexpectedly") no longer exists: the wrapper scripts were removed
  2026-08-04 (see `log/recent.md`); acceptance runs `TOOLS/d3d12-acceptance.py`
  directly with windows on the working desktop.

## Last verified

2026-08-29: writer schema/types source-verified and incremental mpv build
green. No playback/acceptance run; manual VRR validation is pending. Earlier
runtime baseline: 2026-08-03 WARP extended acceptance 32/32 with profiling
enabled and 144 Hz smoke runs at zero drops/delays/mistimes.
